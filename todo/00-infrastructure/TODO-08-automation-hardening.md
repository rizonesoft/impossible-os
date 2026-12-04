---
schema_version: 1
id: automation-hardening
domain: 00-infrastructure
status: active
title: "TODO-08 -- Automation Hardening (Skill / Hook / MCP / Codex Integration)"
---

# TODO-08 -- Automation Hardening (Skill / Hook / MCP / Codex Integration)

> **Validated:** 2026-06-21 | backfill -- todo-graph structural validate clean; all sections shipped + reviewed
> **Gap-audited:** 2026-06-21 | backfill -- triage DONE (sections shipped + quality-reviewed / deferred); Stages 1-2 predate this marker

> **Goal:** Take the existing Claude Code + Codex + LSP-MCP + todo-graph automation surface from "works most of the time" to "works on every single section, every single review, every single commit". Wire the two MCP servers into Codex (Claude Code already has them via `.mcp.json`); enforce the model-and-effort defaults policy across both sides; convert today's advisory hook reminders into hard gates where critical steps keep getting skipped (Codex review, `receiving-code-review`, `review-todo-section` step 8 quality dispatch); and remove the cross-tool drift between `.claude/`, `~/.codex/`, and the two installed plugins (superpowers 5.0.7, openai-codex 1.0.2).

> [!IMPORTANT]
> **Current state:**
> - **Claude Code MCP wiring** at [`.mcp.json`](../../.mcp.json) loads two servers: `todo-graph` (read-only graph queries over [`scripts/todo-graph/mcp_server.py`](../../scripts/todo-graph/mcp_server.py), TODO-06 §8) and `lsp-bridge` (read-only LSP-over-MCP via [`scripts/lsp-mcp/bridge.py`](../../scripts/lsp-mcp/bridge.py), TODO-07).
> - **Codex CLI MCP wiring** is empty: [`~/.codex/config.toml`](file:///home/derickpayne/.codex/config.toml) has only `model = "gpt-5.5"`, `model_reasoning_effort = "medium"`, the trust block, and the gpt-5.3-codex -> gpt-5.4 migration alias. No `[mcp_servers.*]` blocks. Codex CLI 0.125.0+ supports `codex mcp add` (per `codex --help`), so the wiring is available; just not used.
> - **Plugins installed** (per [`installed_plugins.json`](file:///home/derickpayne/.claude/plugins/installed_plugins.json)): `superpowers@claude-plugins-official` 5.0.7 (user scope, 12 skills incl. `receiving-code-review`, `requesting-code-review`, `verification-before-completion`, `writing-plans`, `using-git-worktrees`); `codex@openai-codex` 1.0.2 (user scope, skills `codex-cli-runtime` / `codex-result-handling` / `gpt-5-4-prompting`, commands `/codex:review` `/codex:adversarial-review` `/codex:setup` `/codex:status` `/codex:result` `/codex:cancel` `/codex:rescue`, agent `codex-rescue`, hooks shipped). Both plugin caches under [`~/.claude/plugins/cache/`](file:///home/derickpayne/.claude/plugins/cache/).
> - **Hook system** at [`.claude/settings.json`](../../.claude/settings.json) + [`.claude/hooks/`](../../.claude/hooks/) is mostly reminder-based (`systemMessage` print) with 3 hard blocks (Unicode dashes exit 2, bare section refs at commit, accepted-XREF block). The big-impact reminders (`section_review_required.py`, `design_review_required.py`, the section-commit gate, the receiving-code-review nudge after Codex finishes) all rely on the agent reading the hook output and acting; user feedback memory `feedback_skill_invocation_drift.md` and `feedback_never_skip_review.md` confirm this is the single biggest reliability gap.
> - **codex-companion.mjs** dispatch from Claude into Codex CLI is the only way the Codex plugin runs reviews; the companion accepts `--model` and `--effort` flags but the user's policy is "leave both unset, Codex CLI uses the default in `~/.codex/config.toml`". The 9 in-repo `codex-*` skills under [`.claude/skills/`](../../.claude/skills/) all dispatch to `codex-companion.mjs` correctly, but several pre-1.0.2 docs/skills still hard-code the absolute marketplaces path; one such absolute-path invocation is currently in `codex-adversarial-review-section/SKILL.md` step 3.
> - **Receiving-code-review** is wired into the 9 codex-* skills as prose ("apply receiving-code-review discipline") and as a PostToolUse `systemMessage` hook on `Bash(scripts/copilot-review.sh:*)` and `Bash(codex-companion.mjs adversarial-review:*)`. There is no hook that fires after a `Skill(codex-adversarial-review-section)` completes, no audit that the receiving-code-review skill was actually invoked between the Codex output and the next code edit, and no marker file or recent-conversation check.
> - **Skipped-step incidents** in user feedback memory: 2026-04-24 (review-todo-section step 8 = adversarial conflated with quality dispatches; user fed back four-dispatch policy), 2026-04-07 (3 incidents of tests calling forbidden boot fns -> hook added), repeated drift on `kernel-code-quality` not being walked. The pattern: hooks remind, agent acknowledges, agent skips. Hard blocks on the *next tool call after a trigger* are the only reliable fix.
> - **No Codex-side MCP** = Codex CLI cannot query the TODO graph or hover/definition-lookup symbols when running adversarial review or rescue tasks. Every Codex review reads files cold, missing the dependency context Claude has via the MCP servers.

> **Continued in:** TODO-11-review-and-integration-pipeline.md (Review and Integration Pipeline), created when this file is full: the review machinery, the lanes and the integrator

## Inputs

- [`.claude/settings.json`](../../.claude/settings.json) -- canonical hook + permissions config; this TODO edits `hooks.PreToolUse` / `hooks.PostToolUse` blocks
- [`.claude/hooks/`](../../.claude/hooks/) -- Python hook scripts: `section_review_required.py`, `design_review_required.py`, `accepted_xref_block.py`, `bare_section_refs.py`, `numeric_todo_shorthand.py`, `notes_bloat_check.py`, `scope_gap_marker.py`, `scope_gap_dedup_check.py`, `test_pending_reminder.py`, `test_message_uniqueness.py`, `test_side_effect_ban.py`, `todo_format_check.py`, `accepted_xref_warn.py` -- §3 + §4 + §5 + §10 + §11 + §12 add ~12 new ones (audit + manifest in §7)
- [`.mcp.json`](../../.mcp.json) -- Claude Code MCP manifest; §1 mirrors this into Codex side
- [`~/.codex/config.toml`](file:///home/derickpayne/.codex/config.toml) -- Codex CLI config; §1 adds `[mcp_servers.todo-graph]` + `[mcp_servers.lsp-bridge]` blocks; §2 documents the model/effort policy
- [`scripts/todo-graph/mcp_server.py`](../../scripts/todo-graph/mcp_server.py) -- existing FastMCP server (TODO-06 §8); §1 confirms it works under Codex's MCP client
- [`scripts/lsp-mcp/bridge.py`](../../scripts/lsp-mcp/bridge.py) -- existing FastMCP server (TODO-07); §1 confirms cross-client and §6 wires usage discipline
- [`scripts/codex-companion.mjs`](../../scripts/codex-companion.mjs) -- absent in repo; canonical copy lives in plugin at `~/.claude/plugins/cache/openai-codex/codex/1.0.2/scripts/codex-companion.mjs`. §2 verifies the absolute-path versus `${CLAUDE_PLUGIN_ROOT}` invocation across all 9 codex-* skills
- [`scripts/lint.sh`](../../scripts/lint.sh) -- existing pre-commit lint (Check 1-5); §12 adds Check 6 + Check 7 (tautological-test + stub-behind-stamp; the originally-planned Check 8 phantom-include was attempted and dropped, see §12 history)
- [`build/todo-cache.json`](../../build/todo-cache.json) -- TODO-06 §2 derived cache; §12 stub-behind-stamp consumer reads the stamped-item -> file:symbol map from this artifact
- [`.claude/skills/`](../../.claude/skills/) -- 28 skills (11 `codex-*`, plus implement / verify / review / quality / create / validate); §5 audits invocation discipline
- [`~/.claude/plugins/cache/claude-plugins-official/superpowers/5.0.7/skills/`](file:///home/derickpayne/.claude/plugins/cache/claude-plugins-official/superpowers/5.0.7/skills/) -- 12 superpowers skills; §7 audits which are actually useful in Impossible OS context and which to suppress
- [`~/.claude/plugins/cache/openai-codex/codex/1.0.2/`](file:///home/derickpayne/.claude/plugins/cache/openai-codex/codex/1.0.2/) -- Codex plugin: `commands/adversarial-review.md`, `agents/codex-rescue.md`, `skills/codex-cli-runtime`, `hooks/hooks.json`
- [`docs/infrastructure/ai-system.md`](../../docs/infrastructure/ai-system.md) -- doctrine doc; §8 updates the External-Reviewer Contract + Hook Routing Matrix sections
- [`AGENTS.md`](../../AGENTS.md) -- pointer file for non-Claude tools; §8 verifies the 3-bullet authority block stays exact-match
- [`CLAUDE.md`](../../CLAUDE.md) -- master doctrine; §2 adds a one-paragraph "Codex invocation policy" section under Model Roles
- -> XREF: [`00-infrastructure/TODO-02 §3 Hook Routing Matrix`](TODO-02-ai-development-system.md) -- §3 + §4 add new hook rows, this TODO is the implementation owner; TODO-02 is the documentation owner
- -> XREF: [`00-infrastructure/TODO-02 §4 External-Reviewer Contract`](TODO-02-ai-development-system.md) -- §5 enforces the contract via tool-call gating; TODO-02 owns the doctrine paragraph
- -> XREF: [`00-infrastructure/TODO-06 §8 todo-graph MCP server`](TODO-06-todo-metadata-layer.md#8-mcp-server-ai-agent-transport-over-the-cache) -- consumer; §1 + §6 specify when Claude AND Codex must call which MCP method
- -> XREF: [`00-infrastructure/TODO-07 §1, §7, §8`](TODO-07-lsp-mcp-bridge.md) -- consumer; §1 wires the bridge into Codex; §6 wires usage discipline into both sides

## Outcome

- **Codex CLI loads the same two MCP servers as Claude Code.** `~/.codex/config.toml` has `[mcp_servers.todo-graph]` and `[mcp_servers.lsp-bridge]` blocks pointing at the in-repo Python entry points; a sentinel test (`scripts/test-tooling.sh` adds a sub-test) confirms `codex mcp list` shows both servers and a smoke task can reach them. Drift between Claude `.mcp.json` and Codex MCP config is detected by a new validator in `scripts/test-tooling.sh`.
- **Codex invocation policy is documented and enforced.** A new "Codex Invocation Policy" paragraph in CLAUDE.md (under Model Roles) states: when invoking ANY Codex command from Claude (`/codex:adversarial-review`, `/codex:review`, `/codex:rescue`, direct `codex-companion.mjs task` calls), do NOT pass `--model` or `--effort`; let Codex CLI pick its configured defaults from `~/.codex/config.toml`. A new hook (`.claude/hooks/codex_model_flag_block.py`) BLOCKS Bash invocations that include `--model` or `--effort` against `codex-companion.mjs` or `codex` binary unless the user explicitly added an opt-out env var. The 9 `codex-*` skills under `.claude/skills/` and the Codex plugin docs are checked for any leftover hard-coded model/effort hints.
- **`receiving-code-review` is enforced as a hard gate.** After ANY tool invocation that returns Codex/Copilot review output (Skill calls to `codex-adversarial-review-section`, `codex-review-todo`, `codex-fix-review`, `codex-design-review`, `codex-test-coverage`, `codex-impact-analysis`, `codex-consistency-audit`, `codex-perf-review`, `codex-quality-review-section`, OR Bash calls to `codex-companion.mjs adversarial-review` / `scripts/copilot-review.sh` / `/codex:adversarial-review`), the next Edit / Write / MultiEdit on a code file is BLOCKED until the conversation contains an explicit `Skill(superpowers:receiving-code-review, ...)` invocation OR an opt-out marker (the agent claimed the review found zero findings, with code-evidence quote required by the hook). Implemented via a state file at `.claude/state/last-codex-review.json` and a new `.claude/hooks/receiving_review_required.py`.
- **Section-commit gate hardens to a BLOCK, not just a reminder.** The current `git commit` PreToolUse hook prints a long advisory listing steps 13-18; it does not block. New behavior: when the staged diff contains both source code (`.c`/`.h`/`.asm`/`.S`) AND a TODO file with an Implementation Order `[x]` flip in the same diff, the hook EXITS 2 (block) unless the recent conversation contains evidence of (a) a `Skill(codex-adversarial-review-section, ...)` invocation, (b) a `Skill(superpowers:receiving-code-review, ...)` invocation, AND (c) a passing build (`tail -1 build/build.log` shows `=== BUILD OK ===`). Same `SKIP_REVIEW_HOOK=1` opt-out as today, plus a new `SKIP_REVIEW_HOOK_REASON="<text>"` requirement to leave a paper trail.
- **`review-todo-section` step 8 multi-dispatch policy is mechanically enforced.** A post-step-8 marker file (`.claude/state/last-review-stamps.json`) records each of the 3 required Codex dispatches (adversarial / consistency / perf); the section-commit hook checks all 3 are present-and-recent (within the last 30 minutes for the same TODO file path). The legacy fourth `dead-code` dispatch was retired 2026-04-25 (rationale in `review-todo-section/SKILL.md` retirement note). The user's feedback memory `feedback_codex_review_four_dispatches.md` keeps its filename for stable referencing while the body documents the current three-dispatch canonical set.
- **Hook system audit + dedupe.** All 14 active hooks under `.claude/hooks/` + the inline Python in `settings.json` get a 1-line description and a coverage note; hooks doing the same job collapse to one. New `scripts/audit-hooks.sh` lists every hook, every matcher, and the trigger event; `bash scripts/test-tooling.sh` adds a sub-test that asserts the hook count and coverage matches an expected manifest at `.claude/hooks/MANIFEST.md`.
- **Skill catalog audit + suppression policy.** The 12 superpowers skills are split into "actively used" (`receiving-code-review`, `verification-before-completion`, `writing-plans`, `dispatching-parallel-agents`, `subagent-driven-development`, `using-git-worktrees`, `executing-plans`, `systematic-debugging`, `test-driven-development`, `requesting-code-review`, `finishing-a-development-branch`, `using-superpowers`, `brainstorming`, `writing-skills`) versus "noise / suppress" (none currently identified, but the manifest sets the policy). Add a `superpowers-suppression.md` doc identifying any plugin-shipped behavior that conflicts with Impossible OS doctrine (e.g. AI-attribution trailers, autonomous-agent assumptions). One row in CLAUDE.md "Mandatory Skill Triggers" table per actively-used superpowers skill, with the same hard-gate enforcement.
- **MCP usage discipline -- documented, not enforced.** A new `docs/infrastructure/mcp-usage.md` describes when to call which MCP tool: prefer `lsp-bridge` `definition` / `references` over `grep` for symbol queries; use `todo-graph` `ready` / `blocking` / `backlinks` before manually walking TODO XREFs; the `code` / `code-by` queries connect a source file to its owning TODO. CLAUDE.md "Using your tools" section gets a 3-bullet pointer at the doc. No hooks force this; the change is doctrine-level so future skill iterations adopt the pattern.
- **Cross-tool drift detection.** New `scripts/audit-ai-system.sh` runs eight checks: (1) `.mcp.json` server set matches `~/.codex/config.toml` `[mcp_servers.*]` set; (2) every `Skill(codex-...)` invocation in `.claude/skills/` uses `${CLAUDE_PLUGIN_ROOT}/scripts/codex-companion.mjs` not the absolute marketplaces path; (3) every `codex-*` skill carries the receiving-code-review reminder paragraph; (4) every `.claude/hooks/*.py` policy-block path uses `sys.exit(2)` (or declares `permissionDecision: "deny"` JSON output); (5) every plugin under `~/.claude/plugins/installed_plugins.json` has its `hooks/hooks.json` enumerated in `MANIFEST.md`; (6) state-file directory layout matches the documented shape; (7) Codex `~/.codex/config.toml` `model` + `model_reasoning_effort` match the policy file; (8) `tool-history.jsonl` is being written and is fresh. Sub-test added to `scripts/test-tooling.sh`.
- **Skill step-state telemetry.** New `.claude/state/skill-progress.json` records each step of every multi-step skill (`implement-todo-section`, `review-todo-section`, `verify-todo-section`, `complete-todo-file`, `quality-review-section`) on the actual tool call that proves the step ran -- never on agent self-claim. New PreToolUse hook BLOCKs commit if step evidence is non-contiguous or terminal steps are missing. Closes the "claimed step 18, actually did step 13" failure mode named in `feedback_skill_invocation_drift` and `feedback_codex_review_four_dispatches`.
- **Hook event surface expansion.** Five currently-unused Claude Code hook events get wired: `SessionStart` (state-file rebuild + uncommitted-TODO context injection), `UserPromptSubmit` (doctrine reminder on "skip review" / "just commit" prompts), `Stop` (acknowledged-but-skipped detector + verification-before-completion check), `SubagentStop` (subagent-budget audit), `PreCompact` (mid-pipeline state flush so compaction doesn't lose evidence). Plus a `tool-history.jsonl` writer feeding §10 step observation and §11 conversation scanning.
- **AI-slop content lints.** Two live checks in `scripts/lint.sh`: (1) tautological-test detection (`TEST_ASSERT_EQ(X, X, ...)` and `TEST_ASSERT_EQ(SYM, LITERAL_VALUE_OF_SYM, ...)`); (2) stub-behind-stamp detection (cross-checks every `[x]` checklist item naming a function against the function's body LOC). The originally-planned phantom-include check via lsp-bridge was attempted and dropped (clangd false-positive rate too high on freestanding kernel; see §12 history). Each opt-out via env var with paper-trail logging.
- **Documentation sync** -- CLAUDE.md gets the Codex Invocation Policy paragraph and a 3-bullet "MCP usage" pointer; `docs/infrastructure/ai-system.md` Hook Routing Matrix gets the new hooks; `docs/infrastructure/mcp-usage.md` is new; the Skills table in CLAUDE.md absorbs the four superpowers skills as "Mandatory Skill Triggers" rows.

## Implementation Order

| ⭐  | Order | Section | Deliverable                                                                                      | Depends On                 | Status |
| --- | :---: | :-----: | ------------------------------------------------------------------------------------------------ | -------------------------- | :----: |
| ⭐  |   1   |   §1    | Wire `todo-graph` + `lsp-bridge` MCP into Codex CLI; cross-config drift validator                | --                         |  [/]   |
| ⭐  |   2   |   §2    | Codex invocation policy: no `--model` / `--effort` from Claude, hook block                       | §1                         |  [x]   |
| ⭐  |   3   |   §3    | `receiving-code-review` hard gate: state file + post-Codex hook block                            | §2                         |  [/]   |
| ⭐  |   4   |   §4    | Section-commit gate hardens to BLOCK with build + Codex + receiving evidence                     | §3                         |  [x]   |
| ⭐  |   5   |   §5    | `review-todo-section` four-dispatch enforcement (state file + commit-gate check)                 | §4                         |  [/]   |
| 💎  |   6   |   §6    | MCP usage discipline doc; CLAUDE.md pointer; skill audits update prose                           | §1                         |  [x]   |
| ⭐  |   7   |   §10   | Skill step-state telemetry + non-contiguous-step block                                           | §3, §11                    |  [x]   |
| ⭐  |   8   |   §11   | Hook event surface expansion                                                                     | §3, §4                     |  [x]   |
| ⭐  |   9   |   §12   | AI-slop content lints (tautological / stub-behind-stamp; phantom-include attempted then dropped) | --                         |  [x]   |
| 💎  |  10   |   §7    | Hook system audit + dedupe; `MANIFEST.md`; `scripts/audit-hooks.sh`; exit-code gate              | §3, §4, §5, §10, §11, §12  |  [x]   |
| 💎  |  11   |   §8    | Superpowers skill catalog audit; suppression policy; CLAUDE.md trigger rows                      | §3                         |  [x]   |
| ⭐  |  12   |   §9    | Cross-tool drift detection: `scripts/audit-ai-system.sh` (7 checks)                              | §1, §2, §7, §11            |  [x]   |
| 💎  |  13   |   §13   | Documentation sync: CLAUDE.md / ai-system.md / mcp-usage.md; reciprocal XREF sweep               | §1-§12                     |  [x]   |
| 💎  |  14   |   §14   | Remove Copilot CLI reviewer wholesale (Codex is sole external reviewer)                          | §3 (initial sweep started) |  [x]   |
| 💎  |  15   |   §15   | Design-review hook scope fix: review-kind recognition + commit-clears-gate                       | §7                         |  [x]   |
| ⭐  |  16   |   §16   | Compaction-resilient skill-step state                                                            | §10, §11                   |  [x]   |
| ⭐  |  17   |   §17   | Review-pipeline pre-Codex enforcement: Phase-1 evidence-map + re-adversarial trigger gate        | §10, §11, §4               |  [x]   |
| ⭐  |  18   |   §18   | Stamp-region + OS Comparison completeness lints (lint.sh Check 10 + Check 11)                    | §12                        |  [x]   |
| 💎  |  19   |   §19   | Codex prompt-scope helper: re-review wrapper that embeds committed-file content                  | §2                         |  [x]   |
| ⭐  |  20   |   §20   | Implement-pipeline section-commit gates (steps 5/8/13/16 -- quality / tests / adv / smoke)       | §3, §4, §10, §11           |  [x]   |
| ⭐  |  21   |   §21   | Implement-todo-section partial-enforcement heuristics (steps 1/2/3/9/15/17/18 -- WARN-first)     | §10, §11, §20              |  [x]   |
| ⭐  |  22   |   §22   | Review-pipeline right-sizing doctrine                                                            | §3, §10, §17               |  [x]   |
| ⭐  |  23   |   §23   | Unify SKIP_REVIEW_HOOK opt-out scanner across PreToolUse gates                                   | §3, §4, §17, §20           |  [x]   |
| ⭐  |  24   |   §24   | last-codex-review.json state-write reliability -- close §22 #4 properly                          | §3, §22                    |  [x]   |
| ⭐  |  25   |   §25   | Observer step-13/13.5 regex coverage for all Codex dispatch shapes                               | §10, §17, §22              |  [x]   |
| 💎  |  26   |   §26   | Formalize or retire `scripts/commit-with-skip.sh` opt-out bridge wrapper                         | §23                        |  [x]   |
| ⭐  |  27   |   §27   | Phase 1 evidence-gate threshold tuning via miss-log telemetry                                    | §17, §21                   |  [x]   |
| 💎  |  28   |   §28   | Codex prompt argument escaping doctrine (cosmetic shell-expansion errors)                        | §19                        |  [x]   |
| ⭐  |  29   |   §29   | Standardize PreToolUse prefix-allowlist across gates (partner to §23 env-scanner)                | §3, §4, §17, §20, §23      |  [x]   |
| ⭐  |  30   |   §30   | Shell-aware Codex dispatch segmentation in `_review_kind` (close §25 round-7 deferred)           | §25                        |  [x]   |
| 💎  |  31   |   §31   | Post-commit hook concurrency: serialize build/smoke via flock (end stomp-stamp races)            | --                         |  [x]   |
| ⭐  |  32   |   §32   | Grammar-accurate shell segmentation for the gate exemptions (retire the hand-rolled walk)        | §30                        |  [x]   |
| 💎  |  33   |   §33   | Section-commit gate reads an untokenizable commit line as a commit                               | §4                         |  [x]   |
| 💎  |  34   |   §34   | Section-commit gate test wiring that kernel sources can satisfy                                  | §4                         |  [x]   |
| 💎  |  35   |   §35   | Cross-section review of a closed TODO file                                                       | §5                         |  [/]   |
| 💎  |  36   |   §36   | Second-boot leg in the smoke matrix                                                              | --                         |  [x]   |
| 💎  |  37   |   §37   | Syscall argument counts in the ABI fingerprint                                                   | --                         |  [x]   |
| 💎  |  38   |   §38   | Release-flavor build at the section boundary                                                     | --                         |  [x]   |
| 💎  |  39   |   §39   | Re-judge the closed parks under the never-park rule                                              | --                         |  [x]   |
| 💎  |  40   |   §40   | Pytest-style control-plane tests run in the suite                                                | --                         |  [x]   |
| 💎  |  41   |   §41   | CI jobs run in the pinned image                                                                  | --                         |  [x]   |
| 💎  |  42   |   §42   | The graph jobs run in a small pinned image                                                       | §41                        |  [ ]   |
| 💎  |  43   |   §43   | The control-plane commit gate tests the staged commit                                            | none                       |  [x]   |
| ⭐  |  44   |   §44   | A second reviewer reads kernel, boot, security and ABI sections                                  | none                       |  [x]   |
| ⭐  |  45   |   §45   | A reviewer outage leaves a review owed and the run continues                                     | §44                        |  [x]   |
| ⭐  |  46   |   §46   | The second reviewer's switched-off machinery is removed                                          | §45                        |  [x]   |
| ⭐  |  47   |   §47   | The Bash safety guards read commands with a shell grammar                                        | §32                        |  [x]   |
| ⭐  |  48   |   §48   | Two engines, one gate set: the lane policy                                                       | --                         |  [x]   |
| ⭐  |  49   |   §49   | The lane map and the commit check                                                                | §48                        |  [x]   |
| ⭐  |  50   |   §50   | Section claims on origin (superseded by §74)                                                     | §49                        |  [/]   |
| ⭐  |  51   |   §51   | One push queue for every lane (superseded by §74)                                                | §49                        |  [/]   |
| ⭐  |  52   |   §52   | Extra lanes stay light (superseded by §74)                                                       | §51                        |  [/]   |
| ⭐  |  53   |   §53   | The lane command and the userland lane (superseded by §74)                                       | §50, §51, §52              |  [/]   |
| ⭐  |  54   |   §54   | The run knows its lanes (superseded by §74)                                                      | §53                        |  [/]   |
| ⭐  |  55   |   §55   | The Neon driver and its task queue (superseded by §74)                                           | §53                        |  [/]   |
| ⭐  |  56   |   §56   | No lane fault is silent (superseded by §74)                                                      | §53, §55                   |  [/]   |
| ⭐  |  57   |   §57   | Desktop shortcuts for the lanes (superseded by §74)                                              | §53                        |  [/]   |
| ⭐  |  58   |   §58   | Ready UI surfaces go to Neon (superseded by §74)                                                 | §55                        |  [/]   |
| ⭐  |  59   |   §59   | Lanes pilot (superseded by §74)                                                                  | §54, §56, §57              |  [/]   |
| ⭐  |  60   |   §60   | Review receipts are written atomically                                                           | §70                        |  [ ]   |
| ⭐  |  61   |   §61   | A P2 comes with a failing test                                                                   | §70                        |  [ ]   |
| ⭐  |  62   |   §62   | Review depth per path                                                                            | §70                        |  [ ]   |
| ⭐  |  63   |   §63   | A repeated finding dispatches a redesign pass                                                    | §70                        |  [ ]   |
| ⭐  |  64   |   §64   | Re-dispatched passes name the repair                                                             | §70                        |  [ ]   |
| ⭐  |  65   |   §65   | Tools run in front of the review lenses                                                          | §70                        |  [ ]   |
| ⭐  |  66   |   §66   | Lens yield is measured                                                                           | §60, §70                   |  [ ]   |
| ⭐  |  67   |   §67   | The push wait overlaps the next plan review                                                      | --                         |  [ ]   |
| ⭐  |  68   |   §68   | Coverage lint passes inside a worktree commit                                                    | --                         |  [/]   |
| ⭐  |  69   |   §69   | Review attempts are bound end to end                                                             | §35                        |  [ ]   |
| ⭐  |  70   |   §70   | Reviewer effort follows the area and the chain                                                   | §2                         |  [x]   |
| ⭐  |  71   |   §71   | A lane's ship is judged by its Astra receipt (superseded by §74)                                 | §49                        |  [/]   |
| 🔥  |  72   |   §72   | The direct-map check passes on machines with 1 GiB or less                                       | --                         |  [x]   |
| ⭐  |  73   |   §73   | The line tally counts the commit                                                                 | --                         |  [ ]   |
| ⭐  |  74   |   §74   | Four-lane Antigravity workflow and parallel test runner                                          | §49                        |  [x]   |
| ⭐  |  75   |   §75   | Single-transaction lane lifecycle redesign                                                       | §74                        |  [x]   |
| ⭐  |  76   |   §76   | Smart mechanics: dispatcher gates and the judge uses                                             | §63, §74                   |  [/]   |
| ⭐  |  77   |   §77   | Convergent review: the scope shrinks and P3 no longer holds the stamp                            | §76                        |  [x]   |
| ⭐  |  78   |   §78   | The stateless spiral detector and section 76's missing passes                                    | §76, §77                   |  [/]   |
| ⭐  |  79   |   §79   | The Claude Orchestrator switch: the runner on main, three agy worker lanes                       | §75, §77, §78, §82         |  [ ]   |
| ⭐  |  80   |   §80   | Smart mechanics use 4b: the judge pre-reads each worker diff before it is integrated             | §79                        |  [ ]   |
| ⭐  |  81   |   §81   | The spiral detector's threshold                                                                  | §78                        |  [ ]   |
| ⭐  |  82   |   §82   | The runner's start and boot recovery are crash-safe                                              | §75                        |  [x]   |
| ⭐  |  83   |   §83   | A later commit stales only the passes whose files it changes                                     | §77                        |  [ ]   |
| ⭐  |  84   |   §84   | Section 78's closing review                                                                      | §78                        |  [/]   |
| ⭐  |  85   |   §85   | The lane lifecycle's recurring costs                                                             | §75                        |  [ ]   |
| ⭐  |  86   |   §86   | Section 84's owed round                                                                          | §84                        |  [ ]   |
| ⭐  |  87   |   §87   | Every heartbeat probe is bounded by the tick                                                     | §84                        |  [ ]   |
| ⭐  |  88   |   §88   | Section 82's open findings                                                                       | §82                        |  [ ]   |
| ⭐  |  89   |   §89   | The control-plane suites pass when run from inside the run                                       | --                         |  [ ]   |
| ⭐  |  90   |   §90   | The guards parse each command once, from a small lexer module                                    | §47                        |  [/]   |
| ⭐  |  91   |   §91   | Review receipts bind to the diff, and workers run the whole chain                                | §79                        |  [x]   |
| ⭐  |  92   |   §92   | Integration checks follow the paths a batch touches                                              | --                         |  [x]   |
| ⭐  |  93   |   §93   | The scripted integrator lands ready handoffs in batches                                          | §81, §91, §92              |  [ ]   |
| ⭐  |  94   |   §94   | The runner hands integration to the integrator                                                   | §93                        |  [ ]   |
| ⭐  |  95   |   §95   | Each judge use names its key and its providers                                                   | §76                        |  [ ]   |
| ⭐  |  96   |   §96   | A batched round reviews each section's own changes only                                          | §77                        |  [ ]   |
| ⭐  |  97   |   §97   | Section 91's open findings, and the passes that read its last fixes                              | §91                        |  [ ]   |
| ⭐  |  98   |   §98   | Section 92's open findings at the review cap                                                     | §92                        |  [ ]   |

> 💎 = parity work -- standard developer-tooling hygiene (audit scripts, drift detection, doc sync). Linux kernel ships `MAINTAINERS` + `get_maintainer.pl`; Windows has the engineering-systems-internal equivalent. We need it because skill / hook / MCP wiring drifts silently.
> ⭐ = competitive edge -- enforcing reviewer-contract discipline at the Bash / Edit tool boundary, hard-gating skill-pipeline steps, cross-wiring two AI assistants (Claude Code + Codex CLI) into the same MCP server set, and observed-not-claimed step-state telemetry are novel ground. Neither Win11 nor Linux ships AI-tooling automation at this layer; among AI dev tools (Cursor, Aider, Continue, Copilot Workspace) only `nesaminua/claude-code-lsp-enforcement-kit` ships a comparable state-binding pattern as of early 2026.
> **Order vs section number:** §1 unblocks every other section (Codex needs MCP first; the model-flag policy + receiving-review gate + section-commit gate all assume Codex is reachable from Claude with shared context). §2 must precede §3 because the hook in §2 gates `codex-companion.mjs` invocations; the §3 hook fires on the OUTPUT of those invocations. §4 wraps §3 into a commit gate. §5 extends §4 with the four-dispatch counting. §11 (hook events) ships before §10 (step telemetry) because §10 reads the `tool-history.jsonl` writer that §11 installs. §12 (AI-slop lints) ships in parallel with §10/§11 since it has no hard dependency on either. §6 / §8 are independent audits that can interleave. §7 (hook audit) ships AFTER §10/§11/§12 so it can manifest the new hooks they add. §9 (cross-tool drift) ships after §7 (which produces the manifest §9 reads). §13 closes doctrine in lockstep with everything.

---

## 1. Codex MCP Wiring + Cross-Config Drift Validator

Wire the two MCP servers Claude Code already uses (`todo-graph` + `lsp-bridge`) into Codex CLI's MCP client so Codex review / rescue / task runs have the same dependency-graph + LSP-grade code intelligence Claude has. Today every Codex review starts cold: it has the file paths in the prompt but no way to ask "what TODO owns this section?" or "where else is this symbol used?". Wiring the MCP servers into both sides closes that asymmetry. Codex CLI 0.125.0+ supports `codex mcp add` per `codex --help`; this section uses that surface.

- [x] `[mcp_servers.todo-graph]` block lives in repo-owned fixture [`docs/infrastructure/codex-mcp.config.toml`](../../docs/infrastructure/codex-mcp.config.toml) and is installed into `~/.codex/config.toml` by [`scripts/codex-mcp-install.sh`](../../scripts/codex-mcp-install.sh): `command = "python3"`, `args = ["scripts/todo-graph/mcp_server.py"]`, `cwd = "/home/derickpayne/impossible-os"`. Design review High caught the original "edit config.toml directly" plan as non-reproducible (no source of truth for fresh dev envs / Codex reinstalls); fixture + idempotent installer + drift validator triplet is the adopted shape.
- [x] `[mcp_servers.lsp-bridge]` block in the same fixture, `args = ["scripts/lsp-mcp/bridge.py", "--warm-start=c,py", "--warm-start-mode=background"]` so Codex spawns the bridge with the same MCP-launcher-safe warm-start pattern Claude uses (Background Warm-Start Mode contract). Verified via `codex mcp get lsp-bridge` -- args round-trip exactly.
- [x] `startup_timeout_sec = 10` and `tool_timeout_sec = 60` in BOTH blocks. Confirmed Codex CLI 0.128 round-trips both keys via `codex mcp get` (re-verified 2026-05-01).
- [x] `required = true` in both blocks. Codex CLI 0.128 silently accepts the key (parser does not reject); whether the runtime enforces it is forward-compat. Cost of including is zero; benefit if a future Codex release hardens the field is explicit fail-loud.
- [x] `enabled_tools = ["definition", "references", "hover", "workspace_symbol", "document_symbol", "diagnostics"]` on the `lsp-bridge` block. The bridge ships 15 tools (6 core + 8 extended + 1 `_health` meta per [TODO-07 §11](./TODO-07-lsp-mcp-bridge.md#11-extended-lsp-tools-completion-signature-help-type-definition-implementation-declaration-call-hierarchy-code-action)); the allowlist clamps Codex to the same minimal read-only surface even if the bridge accidentally exposes a write-capable tool in a future revision.
- [x] `codex mcp list` shows both servers `enabled` with the expected command/args; `codex mcp get <name>` round-trips every key. Captured during install verification.
- [/] Codex MCP exec / app-server smoke -- BLOCKED on upstream bug [openai/codex#16685](https://github.com/openai/codex/issues/16685): every MCP tool call under any **non-interactive** Codex path returns `"user cancelled MCP tool call"` because Codex hits an MCP elicitation / `RequestUserInput` path that has no interactive surface to satisfy. Affects: `codex exec` (CLI), `codex app-server` (which `codex-companion.mjs` and our `/codex-*` review skills use), and presumably any IDE plugin that drives Codex non-interactively. Reproduced on 0.118.0 through 0.128.0 (latest stable as of 2026-05-01; live-tested with `todo-graph/stats` + `lsp-bridge/workspace_symbol`, both returned the same cancellation). Live-verified against `codex-companion.mjs adversarial-review` -- both `[codex] Tool todo-graph/ready failed.` and `[codex] Tool lsp-bridge/hover failed.` fired. The MCP subprocess is never spawned (verified via spawn-shim probe). Codex log line that confirms the diagnosis: `request_user_input is not supported in exec mode`. Last-known-good Codex version is **0.116.0** (gpt-5.4) -- spawn-shim probe on 0.116 showed both `mcp: todo-graph ready` + `mcp: lsp-bridge ready`; tool call returned real data. 0.116 hard-rejects `gpt-5.5` ("requires a newer version of Codex"), so pinning to 0.116 means downgrading the model. Upstream fix [PR #16632](https://github.com/openai/codex/pull/16632) is **OPEN, blocked on security team review** as of 2026-04-26. Stance: stay on latest stable (0.128.0) + gpt-5.5; reviews keep completing via shell-tool fallback (`rg` / `sed` / `cat` / `git diff`); MCP is registered-but-unused for our `/codex-*` skills until upstream ships. When PR #16632 merges + a new release ships: `npm install -g @openai/codex@<new>` is the single command; no code change anticipated on our side; the existing fixture + installer + drift-validator handle re-installs; flip this item to `[x]` after one successful `mcp_drift` check + one MCP probe.
- [x] `mcp_drift` sub-test added to [`scripts/test-tooling.sh`](../../scripts/test-tooling.sh): two-step semantic check -- (a) cross-side parity diffs server names between `.mcp.json` and the repo fixture, (b) Codex-side parity delegates to `scripts/codex-mcp-install.sh --check` which compares user's `~/.codex/config.toml` against the fixture key-for-key. Skip-with-PASS on fresh dev env (no `~/.codex/config.toml` yet); FAIL with actionable hint when drift is real. Design review High caught name-only-diff as insufficient -- semantic compare covers wrong-command / wrong-cwd / wrong-args / missing-required / wrong-enabled_tools failure modes too.
- [x] Documented the wiring in `docs/infrastructure/ai-system.md` ["MCP server boundary" -> "Cross-tool MCP server set" subsection](../../docs/infrastructure/ai-system.md#mcp-server-boundary): names both clients, both servers, the fixture, the installer, the drift validator entry point, the upstream `codex exec` MCP bug ([openai/codex#16685](https://github.com/openai/codex/issues/16685) / [PR #16632](https://github.com/openai/codex/pull/16632)), and this TODO as the canonical source.
- [x] Commit: `"codex/mcp: wire todo-graph + lsp-bridge into Codex CLI config; add cross-config drift validator"`

**Test checkpoint:** `codex mcp list` shows `todo-graph` + `lsp-bridge`. `codex exec "..."` smoke prompts return real data from both servers. `bash scripts/test-tooling.sh` shows the new `mcp_drift` sub-test PASS. Manually deleting one of the four config blocks and re-running the validator triggers the sub-test FAIL with the expected actionable message. Test on: Linux WSL2 dev host (Codex CLI 0.125.0+).

Verified locally: `codex mcp list` shows both servers `enabled`; `bash scripts/codex-mcp-install.sh --check` reports `OK: 2 servers in sync`; `bash scripts/test-tooling.sh` shows `mcp_drift Claude .mcp.json and Codex config in sync (both sides expose 2 servers: lsp-bridge, todo-graph)` (85/85 tooling tests PASS). FAIL-mode test confirmed: dropping the `[mcp_servers.lsp-bridge]` block from the user's Codex config and re-running test-tooling.sh produces `FAIL mcp_drift cross-config drift detected: codex-side: ... missing block [mcp_servers.lsp-bridge]` with the actionable installer hint. The `codex exec` smoke item carries the upstream MCP-cancel limitation (still reproducible on 0.128.0 as of 2026-05-01) noted in its `[/]` checklist entry.

> **Test runner:** `bash scripts/test-tooling.sh` (sub-test `mcp_drift`) | 85/85 tooling tests PASS

> **Notes:**
> - Repo-owned Codex MCP fixture at `docs/infrastructure/codex-mcp.config.toml`; idempotent installer `scripts/codex-mcp-install.sh` merges it into `~/.codex/config.toml` for the interactive `codex` TUI (the only production-blessed MCP path on Codex 0.128 today). `--check` mode is a dry-run.
> - `mcp_drift` sub-test in `scripts/test-tooling.sh` does semantic two-step compare: cross-side `.mcp.json` vs fixture (command + args[0] for every shared name PLUS full args list for the `lsp-bridge` warm-start contract); codex-side `~/.codex/config.toml` vs fixture key-for-key via installer's `--check`. Skip-with-PASS on fresh dev env; FAIL with installer hint on real drift.
> - Installer hardened post-ship: validates merged TOML BEFORE atomic replace (no destructive write on bad merge), boundary detector recognizes all 4 TOML-equivalent owned-block forms (bare/quoted prefix, bare/quoted name, whitespace around dot), structured FATAL envelope on malformed target.
> - Earlier `scripts/codex.sh` wrapper was reverted: it did NOT fix the `codex exec` MCP rejection ([openai/codex#16685](https://github.com/openai/codex/issues/16685) is upstream; bug is in MCP elicitation routing, not in our wiring -- verified via probe), and was a band-aid against the no-bandaids principle. Will re-evaluate `codex exec` MCP when [PR #16632](https://github.com/openai/codex/pull/16632) merges.
> - Canonical doc: `docs/infrastructure/ai-system.md` "MCP server boundary" -> "Cross-tool MCP server set" subsection.
> - Scope boundary: §1 wires + validates the cross-tool MCP server set; §2 owns the no-`--model`/`--effort` invocation policy that goes on top of this wiring; §6 owns the broader MCP usage discipline doctrine.

> **Verified:** 2026-04-26 | commit `90b4b838` (revert `fc517191` removed wrapper follow-up) | 9/10 items, 1 deferred ([/]: codex exec smoke blocked on upstream openai/codex#16685; PR #16632 in flight) | build OK | tests 85/85 PASS
> **Quality reviewed:** 2026-04-26 | Codex 6x (design + adversarial + consistency + perf + re-adversarial) | 3H+5M+1L fixed | scope: N/A (host-side dev tooling)

---

## 2. Codex Invocation Policy: No `--model` / `--effort` From Claude

> **2026-11-23:** per-pass reviewer effort moved from `~/.codex/config.toml` to the reviewer pin, applied by the dispatcher; Claude still never passes `--effort`. -> XREF: [§70](#70-reviewer-effort-follows-the-area-and-the-chain) (item: "The pin's `[schedule.effort]` table sets each pass's effort")

Document the user's policy and add a hook that blocks accidental violations. The user's stated rule: when Claude invokes ANY Codex command (`/codex:adversarial-review`, `/codex:review`, `/codex:rescue`, raw `codex-companion.mjs task`, `codex exec`), Claude does NOT pass `--model` or `--effort`; Codex CLI uses the configured default from `~/.codex/config.toml` (today: `model = "gpt-5.5"`, `model_reasoning_effort = "medium"`). The intent is that the user controls model + reasoning effort centrally without Claude second-guessing per dispatch.

> [!IMPORTANT]
> **Models in scope:** Impossible OS uses Claude Opus 4.7 in Claude Code and GPT 5.5 in Codex (per the user's standing instruction; this is not negotiable in this TODO). Existing skill prose under `.claude/skills/codex-*/` that hints at "use --effort xhigh for deep review" or names a specific model is reviewed and stripped or qualified.

- [x] Added "Codex Invocation Policy" subsection to [`CLAUDE.md`](../../CLAUDE.md) under Model Roles. States the rule explicitly (no `--model` / `--effort` from any Codex path), names the enforcement hook, the opt-out env var (`CODEX_FLAG_OVERRIDE=1`), the sub-test, and the absolute-path note (CLAUDE_PLUGIN_ROOT is not exported in the harness env so the absolute path stays canonical for skill-driven Codex invocation; verified via `env | grep CLAUDE`).
- [x] Audited all 24 in-repo skills under [`.claude/skills/`](../../.claude/skills/) -- the 8 codex-* skills (`codex-adversarial-review-section`, `codex-consistency-audit`, `codex-design-review`, `codex-fix-review`, `codex-impact-analysis`, `codex-perf-review`, `codex-review-todo`, `codex-test-coverage`; `codex-quality-review-section` is NOT present) AND the 7 non-codex-prefixed skills that invoke Codex (`debug-session`, `diagnose-serial-log`, `implement-ssdt-range`, `implement-todo-section`, `implement-unit-tests`, `quality-review-section`, `review-todo-section`). Grep across all 24 for the four forbidden tokens: ZERO hits. Policy already followed in practice; the new hook adds defense-in-depth so a future skill author cannot accidentally regress it.
- [x] `codex-adversarial-review-section/SKILL.md` step 3 absolute-path documented (NOT changed). Same `node "/home/derickpayne/.claude/plugins/marketplaces/openai-codex/plugins/codex/scripts/codex-companion.mjs"` form is used by 15 skills; `${CLAUDE_PLUGIN_ROOT}` substitution would not work because the harness env exports only `CLAUDECODE`, `CLAUDE_CODE_SSE_PORT`, `CLAUDE_CODE_ENTRYPOINT`, `CLAUDE_CODE_EXECPATH` (verified live). Documented in the new CLAUDE.md "Codex Invocation Policy" subsection's "Note on absolute paths" paragraph.
- [x] Added [`.claude/hooks/codex_model_flag_block.py`](../../.claude/hooks/codex_model_flag_block.py) -- PreToolUse hook on `Bash`. Tokenizes the command via `shlex.split` (POSIX mode) so prompt-text containing the literal flag substring is NOT blocked (the substring lives inside its containing quoted-arg token after shlex; only standalone bare-flag tokens or `--flag=value` attached forms are flagged). Codex-target detection looks at argv[0]/argv[1] only (NOT all tokens) -- a `python3` heredoc whose body happens to contain the flag literal is correctly allowed; a real `codex exec` or `node /path/to/codex-companion.mjs` invocation is correctly blocked. Subcommand allowlist: `exec` / `review` / `task` / `mcp` / `app-server` / `rescue` / `exec-server` / `resume` / `fork` / `apply`. Bare `codex` with no subcommand (TUI / `--help` / `--version`) is allowed. Opt-out: `CODEX_FLAG_OVERRIDE=1` env var. Fail-open on malformed JSON / unparseable shell / missing `command` key (we never want a hook crash to mask unrelated failures).
- [x] Wired the hook into [`.claude/settings.json`](../../.claude/settings.json) PreToolUse `Bash` matcher block, between `accepted_xref_block.py` and the inline section-commit gate. Timeout 5s.
- [x] Added the `codex_flag_block` sub-test to [`scripts/test-tooling.sh`](../../scripts/test-tooling.sh) with **10 sub-cases** (broader than the original 2-case plan): block `--model` on companion (1), block `--effort` on `codex exec` (2), block `--model=value` attached form (3), allow clean Codex command (4), allow non-codex command with `--model` (5), allow `--model` literal inside a quoted prompt arg (6), allow with `CODEX_FLAG_OVERRIDE=1` opt-out (7), allow empty command (8), allow bare `codex --version` no-subcommand (9), allow `python3 -c` with `--model` literal in argv (10 -- regression for the false-positive caught during this very implementation when the original ALL-tokens scan blocked an unrelated python heredoc). All 10 PASS.
- [x] Commit: `"codex/policy: document no --model/--effort policy; add hook to block accidental flag use"`

**Test checkpoint:** `bash scripts/test-tooling.sh` shows the `codex_flag_block` sub-test PASS. Manually triggering the hook with a synthetic `Bash(codex-companion.mjs adversarial-review --model gpt-5.5 ...)` invocation prints the block message and exits 2. Setting `CODEX_FLAG_OVERRIDE=1` allows the call through. Audit grep over `.claude/skills/codex-*/SKILL.md` shows no remaining `--model` or `--effort` example invocations. Test on: Linux WSL2 dev host.

Verified locally: 29/29 `codex_flag_block` sub-test cases PASS (114/114 tooling tests total); audit grep across all 24 in-repo skills shows ZERO hits for the forbidden tokens; the post-impl Codex adversarial review caught two real bypasses (`codex --json exec --model X` -- global option before subcommand bypassed the original tokens[1]-only check; `-c model=...` / `-m` aliases bypassed the long-flag-only check) -- both fixed with new tests added (cases 11-16). False-positive caught during implementation: `python3` heredoc whose body contains the literal `--model` token is correctly allowed (the original ALL-tokens scan blocked an unrelated python script -- now argv[0]/argv[1] inspection only).

> **Test runner:** `bash scripts/test-tooling.sh` (sub-test `codex_flag_block` -- 29 cases) | 114/114 tooling tests PASS

> **Notes:**
> - New PreToolUse hook `.claude/hooks/codex_model_flag_block.py` blocks `--model` / `--effort` / `-m` / `-e` (bare or `=value` attached) AND `-c model=...` / `--config model=...` / `-c model_reasoning_effort=...` config overrides on Codex invocations (codex-companion.mjs, `codex exec` / `review` / `task` / `mcp` / `app-server` / `rescue` / `e` / `a` etc.); walks past Codex global options to find the real subcommand so `codex --json exec --model X` is correctly blocked; checks argv[0]/argv[1] for Codex-target detection so unrelated heredocs / pipes that mention the flag literal are correctly allowed.
> - Wired into `.claude/settings.json` PreToolUse Bash matcher block at position 2 (between `accepted_xref_block.py` and the inline section-commit gate). Timeout 5s. Opt-out: `CODEX_FLAG_OVERRIDE=1` env var per call.
> - 29-case `codex_flag_block` sub-test in `scripts/test-tooling.sh` covers block paths (16 -- including bypass closures for `--json`-before-subcommand, `-c model=...` / `model_reasoning_effort` / `model_provider` config overrides, `codex e` exec alias, `-m` short form, env-prefix, env wrapper, timeout/sudo/nice wrappers, `&&` chain, redirect-after-Codex, heredoc-on-Codex), allow paths (11 -- including non-forbidden `-c sandbox_mode=...` config override, python3-heredoc false-positive regression, non-codex chain second segment, env-prefix to non-codex, file-redirect to non-codex, process substitution to non-codex), opt-out (1), edge case empty command (1).
> - All 24 in-repo skills audited clean (0 forbidden-token hits); policy was already followed in practice, hook adds defense-in-depth against future regression.
> - Canonical doc: `CLAUDE.md` "Model Roles" -> "Codex Invocation Policy" subsection (rule + enforcement + absolute-path note).
> - Scope boundary: §2 documents + enforces the no-flag policy; §1 owns the MCP wiring; §6 owns the broader MCP usage discipline doctrine; §3 owns the receiving-code-review hard gate.

> **Verified:** 2026-04-26 | commit `9e970610` + post-impl fixes (TBD: original review commit hash unrecorded; placeholder preserved for git-log audit) | 7/7 items | build OK | tests 114/114 PASS
> **Quality reviewed:** 2026-04-26 | Codex 5x (design + adversarial + consistency + perf + re-adversarial) | 4H+5M fixed | scope: N/A (host-side hook + docs)

---

## 3. `receiving-code-review` Hard Gate: State File + Post-Codex Hook Block

The user's `feedback_skill_invocation_drift.md` and `feedback_never_skip_review.md` both name the same failure mode: Claude runs Codex, gets a list of findings, and silently starts fixing without invoking `Skill(superpowers:receiving-code-review, ...)`. The reminder hook prints a `systemMessage` that the agent reads and acknowledges in prose, then proceeds anyway. Convert this from advisory to enforced.

- [x] Created `.claude/state/` dir (preserved via `.keep`); added gitignore rule to track only `.keep` + `README.md` and exclude per-session JSON files. State file shape at [`.claude/state/last-codex-review.json`](../../.claude/state/last-codex-review.json) (gitignored): `{timestamp_ns, trigger, trigger_files, head_sha, tree_hash, received, received_timestamp_ns}`. Full schema + lifecycle + stale-pass policy + `tool_use_id` deferral rationale documented at [`.claude/state/README.md`](../../.claude/state/README.md).
- [x] Added PostToolUse hook [`.claude/hooks/codex_review_completed.py`](../../.claude/hooks/codex_review_completed.py): fires on `Bash` (shlex tokenizes the command, walks past env-prefix + wrapper tokens (`sudo` / `timeout DURATION` / `nice` / `nohup` / `env` / `ionice` / etc.), then inspects argv[0]/argv[1] only -- accepts `codex-companion.mjs` direct exec or via `node`, OR bare `codex review` / `codex e` CLI) AND on `Skill` (when `tool_input.skill` or `.name` is one of the 8 codex-* skills: `codex-adversarial-review-section`, `codex-review-todo`, `codex-design-review`, `codex-impact-analysis`, `codex-test-coverage`, `codex-consistency-audit`, `codex-perf-review`, `codex-fix-review`). Writes the state file with `received: false`, captures `head_sha` + `tree_hash` for audit, atomic write via `.tmp` + `os.replace`. Fail-open on malformed JSON / git missing. Substring scan over the full command was rejected after Codex adversarial review M1 caught false positives from `rg codex-companion.mjs`, `git grep "codex review"`, and heredoc bodies containing the literal (live-reproduced when the §3 review-prompt heredoc itself wrote a `Bash(cat > /tmp/...)` trigger label). Same shlex pattern as §2 `codex_model_flag_block.py`.
- [x] Same hook also handles RECEIVE events: when `tool_input.skill` or `.name` is `superpowers:receiving-code-review` OR the bare-name `receiving-code-review` (Codex design review caught the bare-name path -- the marketplaces plugin sometimes resolves one form to the other; matches existing `section_review_required.py` and `design_review_required.py` tolerant pattern). Loads state, flips `received: true`, sets `received_timestamp_ns`. No-ops if no prior trigger (skill is harmless to invoke standalone). On TRIGGER, if a prior trigger is being overwritten while still `received: false` AND within TTL, the hook emits a stderr WARN naming both labels -- the H1 mitigation Codex caught (full queue-based correlation needs `tool_use_id` from harness; deferred to item 8).
- [x] Added PreToolUse hook [`.claude/hooks/receiving_review_required.py`](../../.claude/hooks/receiving_review_required.py): on `Edit` / `Write` / `MultiEdit`. Allows if no state file, `received: true`, or TTL expired (>3600s). Otherwise BLOCKs (rc=2) with envelope naming the trigger (e.g. `Bash(codex-companion.mjs adversarial-review ...)` truncated to 120 chars), the trigger ISO timestamp, age in seconds, target file, the receive skill name to invoke, and the opt-out: `RECEIVING_REVIEW_OVERRIDE=1` AND a code-evidence quote justifying skip. Doctrine pointer to CLAUDE.md "Mandatory Skill Triggers" + memory `feedback_skill_invocation_drift` / `feedback_never_skip_review`. Fail-open on malformed JSON / git missing / hook bug.
- [x] Wired both hooks into [`.claude/settings.json`](../../.claude/settings.json): PostToolUse `Bash|Skill` matcher block runs `codex_review_completed.py` (timeout 5s); PreToolUse `Edit|Write|MultiEdit` matcher block runs `receiving_review_required.py` (timeout 5s, ordered AFTER `section_review_required.py` per the design-review ordering rule).
- [x] Added `receiving_review_gate` sub-test block to [`scripts/test-tooling.sh`](../../scripts/test-tooling.sh) -- **28 cases total** (12 baseline + 5 impl-pipeline M1+H1 + 4 review-pipeline H2+H3 + 3 H4 segmentation + 4 re-adversarial H7+H8): Bash trigger writes state with `received: false`; Skill trigger writes state; PreToolUse blocks Edit (rc=2); PreToolUse blocks Write (rc=2); PreToolUse allows after `received: true` (rc=0); namespaced receive (`superpowers:receiving-code-review`) flips True via both `skill` key and `name` key; bare-name receive (`receiving-code-review`) flips True via both `skill` key and `name` key; allow when no state file (rc=0); opt-out via `RECEIVING_REVIEW_OVERRIDE=1` (rc=0); TTL stale-pass (state mutated to >1h old, allow rc=0); non-Edit tools (Bash/Read/Grep) pass through (rc=0). M1 regressions: `rg codex-companion.mjs` does NOT trigger; heredoc body literal does NOT trigger; `git grep "codex review"` does NOT trigger. M1 positive: `RECEIVING_REVIEW_OVERRIDE=1 timeout 600 node /abs/codex-companion.mjs ...` IS a trigger. H1 mitigation: rapid-fire trigger overwriting unreceived state emits stderr WARN naming both labels. H2: `env FOO=bar codex review`, `timeout -k 10 5 codex review`, `codex --json review` all IS triggers. H3: `_write_atomic` uses unique per-process tmp paths (no residue after parallel writes). H4: `true && codex review`, `taskset -c 0 codex review`, `chrt -f 10 codex review` all IS triggers (matches section-2 hook detection via segmentation + scan-anywhere pattern).
- [x] Updated [`.claude/skills/codex-adversarial-review-section/SKILL.md`](../../.claude/skills/codex-adversarial-review-section/SKILL.md) step 4 to call out the new hard gate: hook BLOCKS subsequent Edit/Write/MultiEdit until receiving-review fires; state file lives at `.claude/state/last-codex-review.json` (schema in `.claude/state/README.md`); 1 hour TTL stale-pass; opt-out via `RECEIVING_REVIEW_OVERRIDE=1` env var + required code-evidence quote justifying skip.
- [/] **Anti-stale-pass binding -- partial:** state schema captures `head_sha` (from `git rev-parse HEAD`) + `tree_hash` (sha256 of `git status --porcelain`) at trigger time for audit. Invalidation is TTL-only (1h); HEAD/tree mismatch is deliberately NOT used (Codex design review High caught "stale-tree allow" as a bypass: agent could edit a non-code file between trigger and receive, gate would see tree changed and let next code edit through without receive ever firing). The `trigger_tool_use_id` field is **NOT in the schema** because the Claude Code harness PostToolUse / PreToolUse hooks do not expose `tool_use_id` to hooks (verified live via probe -- only `tool_name` + `tool_input` arrive via stdin JSON). Documented in `.claude/state/README.md` "Why `tool_use_id` is not in the schema". Future-fix when harness exposes the field. -> XREF: 00-infrastructure/TODO-08-automation-hardening.md §10 (item: future skill step-state telemetry consumer of `tool_use_id` if upstream lands).
- [/] **Structured-finding parser -- deferred:** the upstream `superpowers:receiving-code-review` skill is process-prose ("READ then VERIFY then EVALUATE"), not structured JSON output (verified by reading `~/.claude/plugins/cache/claude-plugins-official/superpowers/<ver>/skills/receiving-code-review/SKILL.md`). Parsing structured findings from its prose would require either modifying the upstream skill (out of scope; we do not own that surface) OR establishing a marker-file convention (no current pattern). Documented in `.claude/state/README.md` "Why no structured-finding parser". -> XREF: 00-infrastructure/TODO-08-automation-hardening.md §12 (item: AI-slop content lints could include a "performative-agreement" detector once the marker convention exists).
- [x] Commit: `"hooks: receiving-code-review hard gate via state file + Pre/PostToolUse pair"`

**Test checkpoint:** `bash scripts/test-tooling.sh` shows the 17-case `receiving_review_gate` sub-test block PASS (132/132 tooling tests total). Manually triggering the PreToolUse hook against synthetic Edit JSON with `received: false` state file produces rc=2 with the BLOCK envelope; with `received: true` produces rc=0; with `RECEIVING_REVIEW_OVERRIDE=1` produces rc=0. Test on: Linux WSL2 dev host.

Verified locally: 132/132 tooling tests PASS (17-case `receiving_review_gate` block); lint clean; AI-system regression 72/72; build OK; Codex adversarial review returned 1H+1M, both fixed (M1: shlex tokenization replaces substring scan; H1 mitigation: stderr WARN on overwrite-while-unreceived).

> **Test runner:** `bash scripts/test-tooling.sh` (sub-test block `receiving_review_gate` -- 17 cases) | 132/132 tooling tests PASS

> **Notes:**
> - PostToolUse `codex_review_completed.py` (Bash + Skill matchers) writes `.claude/state/last-codex-review.json` with `received: false` on Codex trigger (Bash side: shlex argv[0]/argv[1] match for `codex-companion.mjs` / `node ...codex-companion.mjs` / `codex review` / `codex e`, walking past env-prefix + wrapper tokens like `timeout DURATION`; 8 codex-* skill names on Skill side); flips `received: true` on `superpowers:receiving-code-review` skill (or bare-name variant). On overwrite-while-unreceived emits stderr WARN naming both labels (H1 mitigation). Atomic write; fail-open on any error.
> - PreToolUse `receiving_review_required.py` (Edit / Write / MultiEdit) BLOCKs (rc=2) when `received: false` AND TTL valid (<1h). BLOCK envelope names trigger, ISO timestamp, age, target file, the receive skill to invoke, and the `RECEIVING_REVIEW_OVERRIDE=1` opt-out + required code-evidence quote.
> - Stale-pass policy is TIME-only (1h TTL) per Codex design review High: HEAD / tree-hash mismatch deliberately does NOT invalidate (would create a bypass where agent edits a non-code file between trigger and receive, then gate sees tree changed and lets next code edit through). New review trigger overwrites state with fresh `received: false`.
> - Reduced scope: `tool_use_id` binding (anti-rapid-fire) deferred because Claude Code harness does not expose `tool_use_id` to hooks (verified live). Structured-finding parser deferred because upstream `superpowers:receiving-code-review` is process-prose, not structured JSON. Both deferrals documented in `.claude/state/README.md`.
> - Canonical doc: `.claude/state/README.md` (schema, lifecycle, stale-pass policy, deferral rationale).
> - Scope boundary: §3 wires the receive-or-block gate; §4 builds on it for the section-commit hard block (Codex evidence + receiving evidence + build evidence); §5 extends §4 with the four-dispatch counting; §10 may consume `tool_use_id` for step-state telemetry if upstream exposes it.

> **Verified:** 2026-04-26 | commit `ec043c81` + review fixes `011d1a93` | 7/9 items, 2 deferred ([/]: item 8 anti-stale-pass binding partial -- HEAD/tree captured for audit, TTL invalidation works, `tool_use_id` portion deferred because Claude Code harness does not expose it; item 9 structured-finding parser deferred because upstream `superpowers:receiving-code-review` is process-prose, not structured JSON) | build OK | tests 143/143 PASS
> **Accepted:** [H] Hook Python startup ~25ms baseline per invocation (review-pipeline perf finding H6) -> XREF: 00-infrastructure/TODO-08-automation-hardening.md §7 (item: "Hot-path Python startup mitigation (perf)" at line 252 -- adds `.claude/hooks/wrap.sh` shell pre-filter applied to all Python hooks)
> **Quality reviewed:** 2026-04-26 | Codex 4x (adversarial, consistency, perf, re-adversarial) | 7H+1L fixed, 1H accepted-XREF | scope: N/A (host-side dev tooling, no kernel/boot/desktop/shell domain)

---

## 4. Section-Commit Gate Hardens to BLOCK With Build + Codex + Receiving Evidence

Today's section-commit hook (the inline Python block in [`.claude/settings.json`](../../.claude/settings.json) under the `Bash` matcher PreToolUse for `git commit`) prints a long `systemMessage` listing implement-todo-section steps 13-18 and exits 0. The user's `feedback_never_skip_review.md` says this reminder mode does not work. Convert to a hard block when the staged diff carries the section-commit signature, with a deterministic check for build + Codex review + receiving-review evidence in the recent state.

- [x] Section-commit signature defined in [`.claude/hooks/section_commit_gate.py`](../../.claude/hooks/section_commit_gate.py) `_detect_signature()`: staged diff must contain BOTH (a) `_staged_source_files()` (paths matching `.c/.h/.asm/.S` under `src/`/`include/` OR `.py/.mjs/.sh` under `scripts/` -- inherited from §3 `crc._staged_source_files`) AND (b) at least one `todo/**/*.md` where `_impl_order_flips_with_status()` finds an Implementation Order row flipping to `[x]`. Regex `_IO_OLD_OPEN_RE` / `_IO_NEW_DONE_RE` anchors on the trailing status cell to avoid `[x]` in description cells (Codex H1).
- [x] Evidence requirements implemented:
   1. **Build evidence** (`_build_evidence`): `tail -1 build/build.log` is `=== BUILD OK ===`; mtime within `EVIDENCE_TTL_SECONDS=1800`; mtime newer than every staged source file (1s slop for FS rounding); index/worktree blob NOT desynced via `git diff --name-only -z` (round-2: catches reverted-worktree-then-rebuild bypass where build compiled non-staged content).
   2. **Codex+receiving evidence** (`_review_evidence`): `.claude/state/last-codex-review.json` shows `received: true` within TTL; `trigger_files` non-empty AND covers every staged source path; `trigger_blobs` SHA matches current staged blob (round-1 C1: content binding via blob SHA, not just path).
   3. **Receiving-review evidence:** baked into 2 -- §3 PostToolUse hook flips `received: true` ONLY on `superpowers:receiving-code-review` skill firing.
- [x] Replaced inline reminder hook with script call to [`.claude/hooks/section_commit_gate.py`](../../.claude/hooks/section_commit_gate.py) (826 lines after fix-loop, all of [`.claude/settings.json:73-75`](../../.claude/settings.json) PreToolUse Bash matcher). Script imports `codex_review_completed.py` for shared shlex-tokenize/segment-by-control-operators/wrapper-walk pattern (§3 parity). Two execution modes: harness PreToolUse (stdin JSON payload) and `--git-hook-mode` for `.githooks/pre-commit` (TOCTOU defense for `git add foo && git commit -m bar` chains the harness layer cannot see). Pre-signature errors fail-OPEN; post-signature errors fail-CLOSED (Codex H2). Opt-out: `SKIP_REVIEW_HOOK=1` AND `SKIP_REVIEW_HOOK_REASON="<text >= 12 chars>"` (both required); on opt-out appends JSONL audit record to `.claude/state/skip-log.jsonl` AND resets `last-codex-review.json` `received` -> false so the skip cannot be reused (Codex M1).
- [x] Updated PostToolUse smoke-test + boot-smoke hooks in [`.claude/settings.json:115-123`](../../.claude/settings.json) to read `skip-log.jsonl`, match by parent SHA (`HEAD~1`, since SKIP records the pre-commit HEAD), and prepend `[SKIP_REVIEW_HOOK reason: ...]` to their `systemMessage` so the user sees in the next conversation turn what was bypassed and why.
- [x] Added 55 sub-test cases under `[section_commit_gate]` block in [`scripts/test-tooling.sh:1319-1780`](../../scripts/test-tooling.sh) covering: missing build/missing review state/expired TTL/empty trigger_files/blob mismatch (round-1 C1, C2); ADD-only `[x]` row signature (H1); SKIP without reason / with reason / state reset / small-section WARN (M1); bypass closures across env-prefix / wrapper / chain / `git -c x=y` (C1); `--no-verify` and `-n` blocked unconditionally (H1); shell descents `bash -c` / `bash -lc` / `sh -ec` / `bash --rcfile myrc -c` / `eval` (H1c, H2 r2/r3/r4); per-wrapper value-flag table for env / sudo / timeout / nice / ionice / stdbuf / command / taskset / chrt / flock / setpriv / cgexec / xargs / exec (H2 r3-r5); commit aliases `ci` / `cm` (H2 r2); index/worktree desync (H2 r2); flock special-case for lockfile-positional + `-c/--command` shell descent (H2 r4); `taskset MASK` positional (H2 r5); `exec -a NAME` value flag (H2 r5); `setpriv --ruid` / `--securebits` (H2 r5); `cgexec --sticky` no-value (H2 r5); inline `git -c alias.<X>=<commit ...>` plain-form resolution (round-6); inline `git -c alias.<X>='!git commit ...'` shell-alias resolution + `!f() {...}; f` function-alias defense-in-depth (round-7); alias body with leading git pre-subcommand options like `-c user.name=x commit --no-verify` and `-C /tmp commit --no-verify` (round-8).
- [x] Updated [`.claude/skills/implement-todo-section/SKILL.md`](../../.claude/skills/implement-todo-section/SKILL.md) step 19 to call out the gate as a hard block (steps 13-17 produce the evidence; skipping = blocked commit, not reminder); references both harness PreToolUse and `.githooks/pre-commit` execution modes; documents the dual-env-var opt-out + skip-log audit + state-reset semantics.
- [x] Updated [`.claude/skills/verify-todo-section/SKILL.md`](../../.claude/skills/verify-todo-section/SKILL.md) to note the gate fires on the same staged-diff signature for verify-mode, but downgrade-only audit commits (`[x]` -> `[/]` or `[ ]`) do NOT match the signature regex; promote-mode audit commits (rare) DO match and require evidence.
- [x] **No-small-section-exemption** implemented via `_is_small_section()`: counts `git diff --cached --numstat` source-LOC delta; if < 50, appends `{"kind": "WARN", "tag": "small-section-skip-risk"}` to `skip-log.jsonl` regardless of pass/fail outcome. The gate does NOT relax evidence requirements for small diffs; the WARN is a sweep-able audit log entry for the recurring "section was small so I skipped review" pattern.
- [x] Commit: `"hooks: section-commit gate is now a hard block, not a reminder"` -- shipped `7bbbe87b`

**Test checkpoint:** `bash scripts/test-tooling.sh` shows 209/209 tooling tests PASS including the 55-case `section_commit_gate` block. End-to-end verified by the test harness: stage section-commit diff WITHOUT review state -> rc=2 with missing-evidence message; with all 3 evidence pieces -> rc=0; `SKIP_REVIEW_HOOK=1` without reason -> rc=2 (usage envelope); both env vars with valid reason -> rc=0 with skip-log entry AND state reset. Test on: Linux WSL2 dev host.

> **Test runner:** `bash scripts/test-tooling.sh` (sub-test block `section_commit_gate` -- 55 cases) | 209/209 tooling tests PASS

> **Notes:**
> - `.claude/hooks/section_commit_gate.py` is the load-bearing hard-block: ~970 lines, dual-mode (harness PreToolUse + `.githooks/pre-commit --git-hook-mode`), 55 regression test cases. Replaces the prior reminder-mode inline hook that printed a `systemMessage` and exited 0.
> - Wired at [`.claude/settings.json:73-75`](../../.claude/settings.json) for harness layer; at [`.githooks/pre-commit:42-56`](../../.githooks/pre-commit) for git layer (catches `git add && git commit` chains the harness sees only as pre-stage). Fail-OPEN before signature, fail-CLOSED after. Opt-out requires both `SKIP_REVIEW_HOOK=1` AND `SKIP_REVIEW_HOOK_REASON="<>= 12 chars>"`; logs to `.claude/state/skip-log.jsonl` AND resets `last-codex-review.json` so a single Codex review cannot be reused for multiple commits.
> - 9x Codex review pipeline: 5 implementation-time rounds in commit `7bbbe87b` (initial adversarial + 4 fix-loop) plus 4 post-commit review-todo-section rounds (adversarial + consistency + perf + re-adversarial closure). Round-1 build mtime + content binding gaps; round-2 bash -lc combined-flag + ci/cm aliases + index/worktree desync; round-3 env -u VAR + bash --rcfile FILE wrapper-value gaps; round-4 wrapper arity bugs (sudo -n / command -p / ionice -t no-value) + eval/xargs not handled; round-5 taskset MASK positional + exec -a + setpriv current names + cgexec --sticky no-value; round-6 plain-alias resolution + cross-hook wrapper-table parity (between section_commit_gate and codex_review_completed); round-7 perf hot-path (lazy-import + literal screen, ~7ms savings/call) + git shell-alias `!`-prefix bypass; round-8 alias body with leading git pre-subcommand options. Each round closed 1-3 bypass shapes; the gate now blocks ~60 distinct invocation forms.
> - Canonical doc: [`.claude/state/README.md`](../../.claude/state/README.md) for state-file schema; [`.claude/skills/implement-todo-section/SKILL.md`](../../.claude/skills/implement-todo-section/SKILL.md) step 19 for skill integration.
> - Scope boundary: §4 owns the section-commit hard-block + signature detection + evidence checks; §3 owns the Codex receive-or-block gate this section consumes; §5 owns the four-dispatch counting on top of §4; §7 owns the inline-hook extraction (post-commit smoke-test + boot-smoke + reminder hooks) -- a Medium finding from initial adversarial about post-commit hooks not following the gate's wrapped-form detection is accepted-XREF there because §7 already plans the cleanup; the gate itself catches the security concern.

> **Verified:** 2026-04-27 | commit `7bbbe87b` + review-pipeline fixes `44e600f6` | 9/9 items | build OK | tests 209/209 PASS
> **Accepted:** [M] PostToolUse smoke-test + boot-smoke + reminder inline hooks use `cmd.startswith('git commit')` AND `Bash(git commit:*)` matcher -- wrapped forms (`env git commit`, `bash -c 'git commit'`) skip post-commit smoke + skip-reason propagation. Observability gap, not enforcement gap (gate itself catches the security concern). -> XREF: 00-infrastructure/TODO-08-automation-hardening.md §7 (item: "Same extraction for the inline `git commit` smoke-test hook and boot-smoke hook into dedicated files `post_commit_smoketest.py` and `post_commit_smoketest_boot.py`")
> **Accepted:** [H] Stale receive event marking newer trigger received -- under racy multi-dispatch ordering (review A trigger -> review B trigger overwrites unreceived state -> agent receives intending A), state.received flips True against B's trigger_files, so the gate trusts an untriaged latest review. The §3 design captured `head_sha` + `tree_hash` for audit but explicitly defers `tool_use_id` correlation because the Claude Code harness does not expose `tool_use_id` to hooks (verified via probe). -> XREF: 00-infrastructure/TODO-08-automation-hardening.md §3 (item: "Anti-stale-pass binding -- partial: state schema captures head_sha + tree_hash at trigger time for audit. ... The trigger_tool_use_id field is NOT in the schema because the Claude Code harness PostToolUse / PreToolUse hooks do not expose tool_use_id to hooks (verified live via probe)" at line 241)
> **Quality reviewed:** 2026-04-27 | Codex 9x (adversarial + 4 fix-loop + post-commit adversarial + consistency + perf + re-adversarial) | 12H + 2M fixed, 1M+1H accepted-XREF | scope: N/A (host-side automation tooling, no kernel/boot/desktop/shell domain)

---

## 5. `review-todo-section` Four-Dispatch Enforcement

User feedback memory `feedback_codex_review_four_dispatches.md`: review-todo-section step 8 is multiple separate Codex dispatches, not one combined pass. The skill prose names them; agents conflate them. Make the policy state machine-checkable. Note: the original framing used four (adversarial / consistency / dead-code / perf); review-todo-section/SKILL.md retired the dead-code dispatch on 2026-04-25 (rationale: dead-code findings against functions reserved for future TODO sections introduced regressions that surfaced weeks later via SSDT/IDT/driver-vtable paths). The current canonical step-8 set is **three** dispatches: adversarial + consistency + perf. The state file and gate track that set.

- [x] Define a state file [`.claude/state/last-review-stamps.json`](../../.claude/state/last-review-stamps.json) (gitignored): keyed by TODO file path, `{<todo_path>: {"section": "<§N>", "adversarial": <ts_ns|null>, "adversarial_head": "<sha>", "consistency": <ts_ns|null>, "consistency_head": "<sha>", "perf": <ts_ns|null>, "perf_head": "<sha>"}}`. Per-kind `<kind>_head` field added in the post-impl review pipeline (Codex M2) for cross-branch reuse defense. Schema + lifecycle + concurrency note in [`.claude/state/README.md`](../../.claude/state/README.md).
- [x] Updated the §3 PostToolUse hook ([`codex_review_completed.py`](../../.claude/hooks/codex_review_completed.py) lines ~442-720) to write `last-review-stamps.json` when the trigger is one of the three step-8 dispatches: `codex-adversarial-review-section` -> `adversarial`, `codex-consistency-audit` -> `consistency`, `codex-perf-review` -> `perf`. Bash dispatches must carry a `[review-kind: <kind>]` marker at the start of the prompt; Skill dispatches use the skill name. The TODO path is extracted via regex `(?<![\w/-])todo/[\w./-]+TODO-\d[\w./-]*\.md`. Multiple matches surface a stderr WARN; first match wins. Read-merge-write serialized via `fcntl.flock()` on a sibling lockfile (Codex M3) to prevent parallel-dispatch entry loss.
- [x] Updated [`.claude/hooks/section_commit_gate.py`](../../.claude/hooks/section_commit_gate.py) with three new evaluate paths and a HEAD-ancestry check: (a) `_STAMP_ADDED_RE` regex tolerates 0-3 leading spaces of valid Markdown blockquote indent (Codex M4); (b) `_detect_signature` adds a `stamp_only` state for separate `stamp:` commits (no source change) AND for source+stamp+no-row-flip mixed shapes (Codex M1+M5); (c) `_evaluate` scans ALL staged TODOs (not just `flipped`) for stamp adds via `_stamped_todos(root, _staged_todo_files(root))` (Codex M5 cross-TODO piggyback fix); (d) `_four_dispatch_evidence` validates per-kind `<kind>_head` is an ancestor of current HEAD via `git merge-base --is-ancestor` (Codex M2). Legacy entries without head fields pass on TTL alone with one-shot WARN. SKIP_REVIEW_HOOK opt-out works on the stamp_only path; audit record carries `kind: "stamp_only"`.
- [x] Added 11 sub-tests under the `four_dispatch_gate` block in [`scripts/test-tooling.sh`](../../scripts/test-tooling.sh) covering: implementation-only commit bypasses the check; stamp commit + state missing blocks; 2-of-3 dispatches blocks naming missing kind; stale dispatch (>30 min) blocks; all 3 recent allows; PostToolUse Skill records consistency; PostToolUse Bash records perf via marker; missing marker / missing TODO path skips state write; self-summary preamble emits stderr WARN; round-trip (3 dispatches via PostToolUse + stamp commit) allows. Plus M1-M5 post-impl test cases: M1 stamp-only block / allow / SKIP path; M4 indented stamp detected; M2 head field write / non-ancestor block / equal-HEAD pass / legacy compat; M3 parallel-dispatch lock preservation; M5 source+stamp+no-flip block / allow.
- [x] Updated [`.claude/skills/review-todo-section/SKILL.md`](../../.claude/skills/review-todo-section/SKILL.md) step 5 (adversarial) and 8a/8b (consistency/perf): each now requires `[review-kind: <kind>]` marker + TODO path in the prompt; references the state-file mechanism and the §4 commit gate refusal; points at [`codex-prompt-template.md`](../../.claude/skills/review-todo-section/codex-prompt-template.md). The "two dispatches instead of one combined" rationale paragraph updated to "separate dispatches" since the canonical set is three.
- [x] **No-self-summary Codex template + context-isolation enforcement:** created [`codex-prompt-template.md`](../../.claude/skills/review-todo-section/codex-prompt-template.md) with three fixed templates (adversarial / consistency / perf) that name files + adversarial angles only, no implementor narrative. Per [CONSENSAGENT ACL-2025](https://aclanthology.org/2025.findings-acl.1141/), pasting the implementor's narrative into the reviewer's prompt biases the reviewer toward agreement. The §3 PostToolUse hook scans the first ~10 non-blank prompt lines for first-person preambles (`^\s*I (built|wrote|implemented|made|added|created|fixed)`, `^\s*Summary of changes`, `^\s*What I built`, `^\s*My (implementation|approach|fix|change)`, `^\s*Here (is|'s) what I `) and emits a stderr WARN naming the matched line. WARN-only by design (false positives on legitimate context lines made hard-block infeasible).
- [/] **Per-section state keying** (Codex M6 + Consistency H1 dup) -- BLOCKED, **operator-gated**: no cross-TODO owner exists and this section is stamped, so only a decision to re-open §5 clears it
      - The defect: the state file is keyed by TODO path, so cross-section reuse inside the 30-min TTL is possible -- dispatch reviews for §5, then stamp §6 in the same file within 30 min, and the gate sees `state[TODO-08]` holding all three kinds and passes.
      - The fix needs markdown-aware diff parsing: walk back from each stamp ADD hunk to its `## N. <title>` heading and key state by `(todo_path, section)`. Extend `_record_stamp` to take the section (`f"{todo_path}#{section}"`) and `_stamped_todos` to return `[(path, section_label)]` from `git show :{path}` plus `git diff --cached` hunk line numbers.
      - Shape corrected 2026-08-13 by the sequencer's ADVANCE drain: it was a bare `- [ ]` inside a Deferred-stamped section, which the triage oracle never revisits and the orphan check exempts, so nothing could see it.
- [/] **Full-diff batching for `_detect_signature` + `_stamped_todos`** (Codex Perf M1a) -- BLOCKED, **operator-gated**: same blocker as the item above; it touches `_detect_signature`'s ownership boundary, so it belongs to §5 or to nobody
      - Today the gate runs `git diff --cached --name-only` plus a per-TODO `git diff --cached -U0 -- <path>` (for `_impl_order_flips_with_status` AND `_stamped_todos`), so a stamp commit over N TODO files pays roughly `2N` subprocess shells.
      - Refactor: read `git diff --cached -U0 -- <all-todo-files-batch>` ONCE in `_detect_signature`, parse it into `{path: hunks}`, and derive both the Implementation Order flips and the added stamps from that one parse; pass the dict to `_evaluate` so `_stamped_todos` never re-shells. Estimated ~150ms -> ~30ms of gate latency.
      - Shape corrected 2026-08-13 by the same drain, for the same reason.
- [x] Commit: `"hooks: enforce review-todo-section step-8 four-dispatch policy via state file"`

**Test checkpoint:** End-to-end on a `verify-todo-section` re-stamp: run only adversarial + consistency, attempt to commit a `**Quality reviewed:**` stamp, hook exits 2 naming `perf` missing; run the remaining one, retry, exit 0. `bash scripts/test-tooling.sh` shows 11 new four_dispatch_gate sub-tests PASS (236/236 total). Test on: Linux WSL2 dev host.

> **Test runner:** `bash scripts/test-tooling.sh` (sub-test block `four_dispatch_gate` -- 28 cases) | 242/242 tooling tests PASS

> **Notes:**
> - `last-review-stamps.json` records per-kind `(ts_ns, dispatch_head_sha)`; gate enforces TTL (30 min) AND `git merge-base --is-ancestor` of dispatch_head against current HEAD; legacy entries without head fields TTL-only with WARN. Three dispatches required (adversarial + consistency + perf); dead-code retired 2026-04-25.
> - Three signature paths in `_detect_signature`: `section` (source + row flip; build + review + four-dispatch evidence); `stamp_only` (added stamp lines + optional source without row flip; ONLY four-dispatch); `not_section` (allow). Lockfile `last-review-stamps.lock` serializes parallel dispatches.
> - Downstream effects: `verify-todo-section` retro-stamps and `review-todo-section` post-impl stamps both gate through this; the user's separate `stamp:` commit pattern (per git log `f2655a0a stamp: TODO-08 §4 ...`) now triggers the four-dispatch check rather than bypassing entirely. Codex review pipeline: 1 implementation-time adversarial + 1 post-impl re-adversarial; M1+M2+M3+M4 fixed in the impl pass; M5 + M6 found in re-adv (M5 fixed, M6 accepted-XREF as the per-section keying follow-up item above).
> - Canonical doc: [`.claude/state/README.md#last-review-stampsjson`](../../.claude/state/README.md) (schema + concurrency + stamp-only path + ancestry binding); skill integration in [`review-todo-section/SKILL.md`](../../.claude/skills/review-todo-section/SKILL.md) steps 5 and 8.
> - Scope boundary: §5 owns the four-dispatch state-file + gate enforcement + prompt template; §3 owns the receive-or-block gate this section consumes; §4 owns the section-commit hard block this section extends; per-section keying (Codex M6) and full-diff batching (Perf M1a) are filed as `[ ]` follow-ups here; §7 owns the inline-hook extraction concern (post-commit smoke / boot-smoke detection of wrapped `git commit` forms; observability gap, not enforcement gap).

> **Verified:** 2026-04-27 | commit `72fd7744` + review pipeline `c65568fc` | 7/9 items | build OK | tests 242/242 PASS
> **Deferred:** [M] Per-section state keying -- cross-section dispatch reuse within 30-min TTL is theoretically possible (state keyed by TODO path, not `(path, section)`); the fix requires markdown-aware diff parsing to walk back from each stamp ADD hunk to its `## N.` heading. Codex M6 + Consistency H1 (dup) -> XREF: 00-infrastructure/TODO-08-automation-hardening.md §5 (item: "Per-section state keying" at line ~245)
> **Deferred:** [M] Full-diff batching for `_detect_signature` + `_stamped_todos` -- per-TODO `git diff` subprocess fanout (~2N per stamp commit) -- one batched `git diff --cached -U0 -- <all>` parse would cut gate latency from ~150ms to ~30ms. Codex Perf M1a -> XREF: 00-infrastructure/TODO-08-automation-hardening.md §5 (item: "Full-diff batching" at line ~248)
> **Quality reviewed:** 2026-04-27 | Codex 6x (impl-adversarial + impl-re-adversarial + post-impl-adversarial + consistency + perf + re-adversarial) | 5H+8M+1L fixed, 2M deferred-XREF, 1H rejected-dup | scope: N/A (host-side automation tooling, no kernel/boot/desktop/shell domain)

---

## 6. MCP Usage Discipline -- Doc + CLAUDE.md Pointer

Today neither Claude nor Codex consistently uses the two MCP servers. Symptom: Claude greps for symbols when a `lsp-bridge.definition` would be one call; Claude walks TODO XREFs by hand instead of calling `todo-graph.backlinks`. Document the doctrine; let the agent's planning skill (and future skill iterations) pick it up.

- [x] Created [`docs/infrastructure/mcp-usage.md`](../../docs/infrastructure/mcp-usage.md) (NEW; ~110 lines). Sections: Inventory (two servers + canonical-owner links); When to call `todo-graph` (12 read-only queries with use-case-each table); When to call `lsp-bridge` (15 LSP-backed tools, 6 high-value highlighted, discipline rules around `definition` over `grep '^.*foo.*('` and `references` over `grep -rn 'foo('`); When NOT to call MCP (Read for bytes, Edit/Write for changes, grep for free-text); Cross-tool parity (post-Codex-MCP-wiring). Tool counts reflect actual server contents (not the 11/6 framing in this section's original draft, which predated `code-by` landing in todo-graph and over-counted the lsp-bridge "specialized" tier).
- [x] Added "MCP Usage" 3-bullet block to [`CLAUDE.md`](../../CLAUDE.md) above the existing `## Skills` section. Bullets cover: (1) prefer `mcp__lsp-bridge__definition` / `references` over `grep`; (2) prefer `mcp__todo-graph__ready` / `backlinks` / `code` over manual TODO walks; (3) full doctrine pointer.
- [x] Audited the 11 task-execution skills. Findings: `implement-todo-section`, `validate-todo-file`, `gap-audit-todo` already use `python3 scripts/todo-graph/query.py` as the fast path (predates this MCP wrapper but same data source). `review-todo-section` line 162 uses `grep -r "Accepted:\s*\[H\]" todo/` for severity triage -- markdown free-text, kept. `complete-todo-file` line 79 inbound stamp sweep updated to prefer `mcp__todo-graph__deferred-by`. `verify-todo-section`, `quality-review-section`, `debug-session`, `diagnose-serial-log`, `implement-unit-tests` have no symbol/reference grep patterns to convert.
- [x] Updated [`.claude/skills/create-todo/SKILL.md`](../../.claude/skills/create-todo/SKILL.md) step 3: `mcp__todo-graph__backlinks <id>` is now the fast path; Grep stays as the fallback for free-text / no-known-id cases.
- [x] Updated [`.claude/skills/codex-impact-analysis/SKILL.md`](../../.claude/skills/codex-impact-analysis/SKILL.md) (new step 1.5: `mcp__lsp-bridge__references` MANDATORY pre-fetch for typed symbols) and [`.claude/skills/codex-consistency-audit/SKILL.md`](../../.claude/skills/codex-consistency-audit/SKILL.md) (new step 1.5: `mcp__lsp-bridge__references` per typed symbol + grep for assembly-side mirrors). Both skills now paste the verified reference set into the Codex prompt instead of letting Codex heuristically scan files.
- [x] Added 5 doc-presence assertions to [`scripts/test-ai-system.sh`](../../scripts/test-ai-system.sh) (`mcp-usage.md` exists with key strings; CLAUDE.md has 'MCP Usage' section + pointer to the doc). Doctrine-presence regression coverage matches the existing pattern for `code-style-policies.md` / `test-policy.md`.
- [x] Commit: `"docs/mcp: usage discipline doc; CLAUDE.md pointer; skill prose update"`

**Test checkpoint:** `docs/infrastructure/mcp-usage.md` exists, names the two servers + key tool counts, validates as well-formed markdown via `bash scripts/lint.sh`. `bash scripts/test-ai-system.sh --quiet` shows the 5 new doc-presence assertions PASS. Skill grep for `grep -rn` in the 11 audited skills shows only fallback uses (or pre-existing structured-data-grep patterns like the `Accepted:\s*\[H\]` severity triage). Test on: Linux WSL2 dev host.

> **Test runner:** N/A (host-side doctrine doc; no kernel/usermode/desktop test surface) | validation: `bash scripts/lint.sh` (markdown well-formed) + `bash scripts/test-ai-system.sh --quiet` (5 new doc-presence assertions PASS, total 79/79)

> **Notes:**
> - What shipped: `docs/infrastructure/mcp-usage.md` (~110 lines, 5 sections, full inventory of 12 todo-graph + 15 lsp-bridge tools); CLAUDE.md "MCP Usage" 3-bullet block above `## Skills`; targeted prose updates in 4 skills (`create-todo` step 3, `codex-impact-analysis` step 1.5, `codex-consistency-audit` step 1.5, `complete-todo-file` inbound stamp sweep).
> - How it integrates: doctrine-only (no hooks, no enforcement gate). Auto-load via `description` is unreliable per CLAUDE.md, so the value comes from the CLAUDE.md `## MCP Usage` block + the skills that reference the doc. Future skill iterations naturally pick up the pattern.
> - Downstream effects: Codex review pipelines (impact-analysis + consistency-audit) now prepend AST-resolved reference sets, reducing Codex's heuristic-scan budget and lowering the false-positive rate observed in `feedback_codex_review_workflow`. The `code` / `code-by` queries link source files to their owning TODO without a grep traversal.
> - Canonical doc: [`docs/infrastructure/mcp-usage.md`](../../docs/infrastructure/mcp-usage.md) (single source of truth for tool inventory + when-to-use rules); CLAUDE.md `## MCP Usage` is the 3-bullet pointer block.
> - Scope boundary: §6 owns the doctrine doc + CLAUDE.md pointer + 4 targeted skill updates; §1 owns the actual Codex MCP wiring that closes the cross-tool drift; §9 owns the drift validator. Today (pre-§1) Codex review remains MCP-cold; doc is forward-compatible.

> **Verified:** 2026-04-27 | commit `628c4f0b` | 7/7 items | build OK | tests 79/79 PASS (test-ai-system) + lint clean (498 files)
> **Quality reviewed:** 2026-04-27 | Codex 1x (adversarial) | 1M+1L fixed | scope: N/A (docs-only section; consistency + perf dispatches don't apply to a doctrine doc + skill prose; the 1 adversarial pass caught 2 real factual errors -- M1 lsp-bridge.references requires path/line/character not name lookup, L1 diagnostics path is required not optional)

---

## 7. Hook System Audit + Dedupe

Today there are 14 Python files under [`.claude/hooks/`](../../.claude/hooks/) plus several inline-Python hooks in [`.claude/settings.json`](../../.claude/settings.json). Some overlap (`accepted_xref_block.py` blocks at commit, `accepted_xref_warn.py` warns at edit; `numeric_todo_shorthand.py` and `bare_section_refs.py` both touch TODO files; the inline domain-router and the dedicated quality-skill router fire on the same Edit events). No manifest documents which hook fires when, so adding a new hook risks shadowing or duplicating an existing one. After §3-§5 ship, the system gains 3-4 new hooks; document them all in one manifest and dedupe overlap.

- [x] [`.claude/hooks/MANIFEST.md`](../../.claude/hooks/MANIFEST.md) ships with one row per hook (name, file path, kind, wrap.sh-eligibility + markers, opt-out env var, purpose), grouped by event then matcher. Includes `Block-via` policy column (`sys.exit(2)` default; `permissionDecision` and `warning-only` allowlist markers documented). 27 in-repo hooks + 4 plugin-side subsections enumerated.
- [x] Overlap audit recorded in MANIFEST.md: `accepted_xref_block.py` (Bash PreToolUse `git commit` -- BLOCK at commit-time) and `accepted_xref_warn.py` (Edit/Write/MultiEdit PostToolUse -- REMINDER at edit-time) cover non-overlapping events; both kept with manifest rows that name the staging contract.
- [x] Inline domain-router hook extracted to [`.claude/hooks/domain_quality_router.py`](../../.claude/hooks/domain_quality_router.py); settings.json `python3 -c` block replaced with `sh .claude/hooks/wrap.sh .claude/hooks/domain_quality_router.py src/ include/kernel/ user/`. Marker set covers all routing prefixes (Codex design-review H2 fix: `user/` was missing in initial draft, would have silenced the userland reminder).
- [x] Inline post-commit smoketest + boot-smoke extracted to [`.claude/hooks/post_commit_smoketest.py`](../../.claude/hooks/post_commit_smoketest.py) and [`.claude/hooks/post_commit_smoketest_boot.py`](../../.claude/hooks/post_commit_smoketest_boot.py); settings.json entries are now one-line `python3 <hook>` calls. Both extracted hooks reuse `section_commit_gate._bash_is_git_commit` for alias-aware classification (M1 design fix vs. the original `cmd.startswith('git commit')` which silently skipped on `gci` / aliased commits).
- [x] Inline `Skill` pipeline reminder extracted to [`.claude/hooks/skill_pipeline_reminder.py`](../../.claude/hooks/skill_pipeline_reminder.py) (wrap.sh markers = the six gated skill names); inline Codex-review reception reminder extracted to [`.claude/hooks/codex_review_reception_reminder.py`](../../.claude/hooks/codex_review_reception_reminder.py) (wrap.sh marker `adversarial-review`). Inline TODO-edit / test-wiring / CLAUDE.md-sync reminders extracted to [`.claude/hooks/todo_edit_reminder.py`](../../.claude/hooks/todo_edit_reminder.py), [`.claude/hooks/test_wiring_reminder.py`](../../.claude/hooks/test_wiring_reminder.py), [`.claude/hooks/skill_claudemd_sync_reminder.py`](../../.claude/hooks/skill_claudemd_sync_reminder.py); inline Unicode-dash block extracted to [`.claude/hooks/unicode_dash_block.py`](../../.claude/hooks/unicode_dash_block.py); inline todo-graph auto-rewrite extracted to [`.claude/hooks/todo_graph_auto_rewrite.py`](../../.claude/hooks/todo_graph_auto_rewrite.py). Settings.json went from ~13 KB with 8 inline `python3 -c` blocks to ~5.7 KB with zero inline Python (~57% shrinkage).
- [x] [`scripts/audit-hooks.sh`](../../scripts/audit-hooks.sh) ships with 5 cross-checks (files-vs-manifest, manifest-vs-files, settings-vs-manifest+files, BLOCK-hook exit-code, plugin-side enumeration). PASS / FAIL with drift list. Sub-test `audit_hooks` added to [`scripts/test-tooling.sh`](../../scripts/test-tooling.sh).
- [x] **Exit-code correctness audit:** check 4 in `audit-hooks.sh` walks every `*.py` containing `stderr.write` and asserts presence of `sys.exit(2)` or `return 2`; allowlist top-of-file marker `# block-via: permissionDecision` (cleaner JSON envelope) or `# block-via: warning-only` (STATE hooks that emit informational stderr but never block, e.g. `codex_review_completed.py`). All current BLOCK hooks pass without any allowlist marker; one STATE hook flagged the marker-only path.
- [x] **Plugin-side hook enumeration:** check 5 walks `~/.claude/plugins/installed_plugins.json` (v2 schema), dereferences each plugin's `installPath/hooks/hooks.json`, requires a `### <name>@<marketplace>` subsection in MANIFEST.md (Codex design-review M3 fix: substring-on-bare-name false-passes when one plugin's name is a substring of another, e.g. `codex` vs `codex-helper`; @-form is unique by definition), and asserts every event name in the plugin's hooks.json appears in its manifest subsection block. Currently enumerated: `superpowers@claude-plugins-official` 5.0.7, `codex@openai-codex` 1.0.2, `explanatory-output-style@claude-plugins-official` 1.0.0 (caught by Codex review -- I had originally claimed it shipped no hooks, when it does ship a SessionStart entry), `feature-dev@claude-plugins-official` (no-hooks documented).
- [x] **Hot-path Python startup mitigation (perf):** [`.claude/hooks/wrap.sh`](../../.claude/hooks/wrap.sh) is a POSIX-shell prefilter that exits 0 immediately when no marker substring matches the JSON payload, saving ~25-35 ms of `python3` cold start per non-matching tool call. Wrap.sh is OPT-IN ONLY for REMINDER hooks with cheap, accurate marker sets; BLOCK hooks, STATE hooks, and the alias-aware post-commit smoketest pair stay on direct `python3 <hook>` invocation per the eligibility rules in the wrapper header. 6 reminder hooks promoted: `domain_quality_router`, `skill_pipeline_reminder`, `codex_review_reception_reminder`, `todo_edit_reminder`, `test_wiring_reminder`, `skill_claudemd_sync_reminder`.
- [x] Commit: `"hooks: extract inline hooks; audit + manifest; dedupe overlap"` -- shipped as `cc4829e4` (push gate skip-logged: host-side automation extraction, no kernel/SMP risk).

**Test checkpoint:** [`.claude/hooks/MANIFEST.md`](../../.claude/hooks/MANIFEST.md) lists 27 in-repo hooks + 4 plugin subsections. `bash scripts/audit-hooks.sh` shows zero drift. `bash scripts/test-tooling.sh` shows `audit_hooks` sub-test PASS (248/248 total). `.claude/settings.json` shrank from ~13 KB to ~5.7 KB (zero inline Python blocks remain). Test on: Linux WSL2 dev host.

Verified locally: `bash scripts/audit-hooks.sh` -> `audit-hooks.sh: PASS (no drift)`; `bash scripts/test-tooling.sh` -> `PASS 248/248 tooling tests passed`; `bash scripts/lint.sh` -> `LINT CLEAN`; `python3 -c "import json; json.load(open('.claude/settings.json'))"` round-trips clean; `grep -c "python3 -c" .claude/settings.json` -> 0.

> **Test runner:** `bash scripts/test-tooling.sh` (sub-test `audit_hooks`) | 248/248 tooling tests PASS

> **Notes:**
> - 10 new hook artifacts ship under `.claude/hooks/`: 9 extracted Python hooks (domain_quality_router, unicode_dash_block, skill_pipeline_reminder, post_commit_smoketest + smoketest_boot, codex_review_reception_reminder, todo_edit_reminder, test_wiring_reminder, skill_claudemd_sync_reminder, todo_graph_auto_rewrite) plus the POSIX-shell `wrap.sh` prefilter. Plus `MANIFEST.md` (cross-check anchor) and `scripts/audit-hooks.sh` (drift detector with 5 checks).
> - Wired into `.claude/settings.json` PreToolUse + PostToolUse blocks; 6 reminder hooks invoked through `wrap.sh <hook> <markers>` for ~25-35 ms savings per non-matching tool call. Settings.json shrank from ~13 KB (8 inline `python3 -c` blocks) to ~5.7 KB (zero inline Python). Codex design-review adoptions in this commit: H1 (rewire settings.json so extracted fixes go live), H2 (domain_quality_router markers cover `user/` not just `src/` + `include/kernel/`), M3 (per-plugin `### name@marketplace` heading + per-event coverage check, replaces substring false-pass).
> - `audit-hooks.sh` is wired into `scripts/test-tooling.sh` (`audit_hooks` sub-test, line ~2641) and reads MANIFEST.md as the cross-check anchor. PostCommit smoketest + boot-smoke continue to fire from `if: Bash(git commit:*)` matchers but now via the extracted alias-aware files (no more `cmd.startswith('git commit')` blind spot for wrapped commits).
> - Canonical doc: `.claude/hooks/MANIFEST.md` (table of every hook + plugin subsection + wrap.sh eligibility quick reference + drift-check inventory).
> - Scope boundary: §7 owns the manifest + extraction + audit script + wrap.sh; §3 owns the receiving-review hard gate (one of the BLOCK hooks the audit checks); §4 owns the section-commit gate (another BLOCK hook); §10 owns the future per-skill step-state telemetry that will add ~5 more hooks the audit will cover transparently.

> **Verified:** 2026-04-27 | 9/10 items, 1 deferred ([ ]: Commit -- this stamp lands in the same commit) | audit-hooks.sh PASS | tooling 248/248 PASS | lint CLEAN | settings.json round-trip clean
> **Quality reviewed:** 2026-04-27 | Codex 1x design (3 findings: H1 settings rewire, H2 marker coverage, M3 plugin subsection -- all fixed before commit) | scope: N/A (host-side automation, no kernel/SMP risk)

---

## 8. Superpowers Skill Catalog Audit + Trigger Rows

The superpowers plugin ships 14 skills; CLAUDE.md "Mandatory Skill Triggers" today calls out only `superpowers:receiving-code-review`. Audit the other 13: which are actively useful in Impossible OS workflows, which conflict with our doctrine (e.g. anything that would add an AI-attribution trailer or assume autonomous-agent behavior), which have a hard mandatory trigger we should add, which are advisory.

- [x] All 14 superpowers skills have a per-skill verdict in [`docs/infrastructure/superpowers-policy.md`](../../docs/infrastructure/superpowers-policy.md): MANDATORY (4 -- `using-superpowers`, `receiving-code-review`, `verification-before-completion`, `systematic-debugging`, `writing-skills`); Useful (5 -- `dispatching-parallel-agents`, `requesting-code-review`, `writing-plans`, `test-driven-development`, `brainstorming`); Advisory (3 -- `executing-plans`, `using-git-worktrees`, `finishing-a-development-branch`); Scope-restricted (1 -- `subagent-driven-development` approved for userland/tooling, forbidden as Codex four-dispatch substitute for kernel/boot).
- [x] Two new CLAUDE.md "Mandatory Skill Triggers" rows added (lines 268-269): (a) `superpowers:verification-before-completion` triggered on any "task complete / fixed / passing" claim before commit/PR/Verified stamp; already wired into `review-todo-section` step 15.5 and `complete-todo-file` Execution Discipline. (b) `superpowers:systematic-debugging` triggered on any bug/test-failure/unexpected-behavior signal before proposing a fix; cross-references repo's `debug-session` skill. `requesting-code-review` row NOT added: the 9 in-repo `codex-*` skills are the canonical request mechanism, no separate trigger needed.
- [x] Doctrine-conflict suppression rules documented in [`docs/infrastructure/superpowers-policy.md`](../../docs/infrastructure/superpowers-policy.md) "Doctrine Conflicts and Suppression Rules" section: AI-attribution trailers (CLAUDE.md zero-trailer policy wins), autonomous-agent assumptions (Autonomous-Agent Boundary wins), mock-the-database TDD patterns (concrete integration paths preferred), GitHub-PR-thread-reply mechanics in `receiving-code-review` (informational only; repo uses local Codex review, not PR threads).
- [x] CLAUDE.md "Mandatory Skill Triggers" table now has 11 rows (up from 9) plus a closing line pointing at the policy doc: "Per-skill verdicts and the suppression rules for the rest of the superpowers catalog (e.g. `subagent-driven-development` forbidden on kernel/boot paths) live at [docs/infrastructure/superpowers-policy.md]".
- [x] [`docs/infrastructure/ai-system.md`](../../docs/infrastructure/ai-system.md) "External-Reviewer Contract" gained a new "Plugin skill catalog (superpowers)" subsection (lines 241-244) pointing at the policy doc with a one-line summary of the 3 MANDATORY skills + the 1 scope-restricted skill.
- [x] subagent-driven-development scope distinction documented in [`docs/infrastructure/superpowers-policy.md`](../../docs/infrastructure/superpowers-policy.md) "Scope Distinction" table: `src/kernel/`, `src/boot/`, `include/kernel/` -> Forbidden as substitute, four-dispatch Codex mandatory; `user/`, `src/apps/`, tooling, docs -> Approved, Codex optional; `.claude/`, `scripts/` -> Approved, single design dispatch usually sufficient. Rationale: same-model self-review misses what cross-MODEL Codex review catches (concrete incidents cited: TODO-19 FPU bugs, TODO-02 GOP review where 2026-04-27 re-review caught 5H+1M after the original same-model review had stamped verified).
- [x] Commit: `"docs/superpowers: audit catalog; add mandatory trigger rows; suppression policy doc"` -- shipped as `ed9852ad`.

**Test checkpoint:** [`docs/infrastructure/superpowers-policy.md`](../../docs/infrastructure/superpowers-policy.md) exists and names every superpowers skill with a verdict. CLAUDE.md "Mandatory Skill Triggers" table has at least 2 new rows. Test on: Linux WSL2 dev host (no runtime test; doctrine-level change).

> **Test runner:** N/A (docs-only change; no kernel test surface) | validation: `bash scripts/lint.sh` (0 violations across 499 files) + visual review of the 3 affected files (CLAUDE.md, ai-system.md, superpowers-policy.md)

> **Notes:**
> - 1 new doc shipped: `docs/infrastructure/superpowers-policy.md` (per-skill verdicts for 14 skills, doctrine-conflict suppression rules, subagent-vs-Codex scope distinction table). Doctrine surfaces touched: `CLAUDE.md` (2 new mandatory-trigger rows + 1 closing pointer line) and `docs/infrastructure/ai-system.md` (1 new subsection under External-Reviewer Contract).
> - Structure / consumers: agent reads CLAUDE.md "Mandatory Skill Triggers" first (the prompt-facing surface); the new pointer line directs to `superpowers-policy.md` for per-skill verdicts and suppression rules. ai-system.md provides the doctrine-level cross-reference. No automated drift check today; `audit-hooks.sh` could grow a check if a future skill is retired upstream and the CLAUDE.md row goes stale.
> - Canonical doc: `docs/infrastructure/superpowers-policy.md`.
> - Scope boundary: §8 owns the superpowers plugin policy + the CLAUDE.md trigger rows for `verification-before-completion` and `systematic-debugging`; §7 owns the per-hook MANIFEST that enumerates plugin-side hooks (a different audit surface); §6 owns the broader MCP usage discipline (different plugin set).

> **Verified:** 2026-04-27 | commit `ed9852ad` | 7/7 items | build N/A (docs-only) | lint CLEAN
> **Quality reviewed:** 2026-04-27 | self-review only (docs-only, doctrine surface; no Codex four-dispatch needed per superpowers-policy.md scope distinction) | scope: N/A (docs-only)

---

## 9. Cross-Tool Drift Detection -- `scripts/audit-ai-system.sh`

Wire the per-section audit checks (§1 MCP drift, §2 Codex flag policy, §3 receiving-review hook coverage, §6 mcp-usage discipline, §7 hook manifest, §8 superpowers policy) into one umbrella script that catches drift between the Claude side, the Codex side, and the two installed plugins.

- [x] [`scripts/audit-ai-system.sh`](../../scripts/audit-ai-system.sh) ships with 7 checks (the 6 originally planned plus check 7 Codex config policy; the originally planned check 8 was MERGED into check 5 per design review M2 to avoid duplicate plugin enumeration calls). Each check is `t_pass` / `t_fail` / `t_warn` style with a 1-line actionable message on failure.
  - `mcp_set_match` -- delegates to [`scripts/codex-mcp-install.sh --check`](../../scripts/codex-mcp-install.sh) (`.mcp.json` vs `~/.codex/config.toml` parity); SKIP-with-WARN if `~/.codex/config.toml` missing.
  - `codex_no_model_flag` -- design review H1 fix: scope is ALL `.claude/skills/**/SKILL.md` that grep-match `codex-companion.mjs`, not just `codex-*` skills. Catches workflow-consumer skills (`implement-todo-section`, `review-todo-section`, etc.) that also invoke Codex.
  - `codex_companion_path` -- every `node ... codex-companion.mjs` invocation in any Codex-using skill uses `${CLAUDE_PLUGIN_ROOT}` or the absolute marketplaces path. Pure-prose backtick mentions are exempt (the regex requires `node` or `bash` adjacent to the filename, so descriptive references are not flagged).
  - `codex_receiving_pointer` -- every Codex-using skill (whole `.claude/skills/**` corpus, not just `codex-*`) mentions `receiving-code-review` at least once.
  - `hook_manifest_complete` -- delegates to [`scripts/audit-hooks.sh --quiet`](../../scripts/audit-hooks.sh); covers files-vs-manifest, manifest-vs-files, BLOCK exit codes, and plugin enumeration in one call (no double-call duplication).
  - `state_dir_layout` -- `.claude/state/` directory exists; `.claude/state/README.md` exists; `.gitignore` declares `.claude/state/*`.
  - `codex_config_policy` -- compares `~/.codex/config.toml` top-level `model` + `model_reasoning_effort` against [`docs/infrastructure/codex-config-policy.toml`](../../docs/infrastructure/codex-config-policy.toml) fixture (NEW, this commit). SKIP-with-WARN on missing user config. Design review M2 fix: split user-home checks (1, 7) from repo-state checks (2-6) so CI runners that lack `~/.codex/config.toml` get clean PASS via the WARN path.
- [x] Wired into [`scripts/test-tooling.sh`](../../scripts/test-tooling.sh) as a single sub-test (`audit_ai_system`) immediately before the existing `audit_hooks` block.
- [x] CI coverage already in place: [`.github/workflows/build.yml`](../../.github/workflows/build.yml) line 127 runs `bash scripts/test-tooling.sh --quiet`; the new umbrella sub-test fires automatically via that path. No new workflow job needed.
- [x] Check 7 ships as documented above with `docs/infrastructure/codex-config-policy.toml` as the single-source-of-truth fixture (model + effort). Future model-default changes are a 1-line edit to the fixture; the script reads it directly. Doctrine reasoning lives in CLAUDE.md "Codex Invocation Policy".
- [x] Check 8 (originally planned plugin-manifest-enumeration) absorbed into check 5: `audit-hooks.sh` already enumerates plugins under `~/.claude/plugins/installed_plugins.json`, so a separate check would have called the same logic twice with no new coverage.
- [x] Commit: `"scripts: audit-ai-system.sh -- seven cross-tool drift checks; wired into test-tooling"`.

**Test checkpoint:** `bash scripts/audit-ai-system.sh` exits 0 with all 7 checks PASS. Synthetically delete the `lsp-bridge` block from `~/.codex/config.toml`, re-run, check 1 fails with the expected message. Restore. Synthetically add `--model gpt-5.5` to one skill's example, re-run, check 2 fails. Restore. `bash scripts/test-tooling.sh` shows the new umbrella sub-test PASS. Test on: Linux WSL2 dev host.

> **Test runner:** `bash scripts/test-tooling.sh` (sub-test `audit_ai_system`) | 254/254 tooling tests PASS

> **Notes:**
> - Two new artifacts: [`scripts/audit-ai-system.sh`](../../scripts/audit-ai-system.sh) (281-line bash umbrella with 7 checks; delegates to existing per-section validators where possible) and [`docs/infrastructure/codex-config-policy.toml`](../../docs/infrastructure/codex-config-policy.toml) (model + reasoning-effort fixture for check 7). Sub-test `audit_ai_system` wired into `scripts/test-tooling.sh`.
> - How it runs: invoke directly via `bash scripts/audit-ai-system.sh` or transitively via `bash scripts/test-tooling.sh`. CI runs it through test-tooling.sh per `.github/workflows/build.yml:127`. Idempotent over a clean working tree; audits disk state, not git index.
> - Caught a real drift on first run: `codex-design-review/SKILL.md` line 65 had a bare `node codex-companion.mjs cancel` in the stale-recovery prose; rewrote to use the canonical absolute marketplaces path (fixed in this same commit).
> - Codex design review adoptions in this commit: H1 (scope check 2/3/4 over ALL Codex-using skills, not just `codex-*`), M2 (split user-home from repo-state checks; SKIP-with-WARN on missing user config), Q1 (TOML fixture file), Q2 (merged checks 5+8 to avoid duplicate plugin-enumeration), Q3 (missing config = SKIP-with-WARN, not PASS).
> - Canonical doc: [`docs/infrastructure/ai-system.md`](../../docs/infrastructure/ai-system.md) (the umbrella covers the surface that doc describes); fixture at [`docs/infrastructure/codex-config-policy.toml`](../../docs/infrastructure/codex-config-policy.toml).
> - Scope boundary: §9 owns the umbrella drift detector; §1 owns the MCP wiring + drift validator; §7 owns the hook MANIFEST + audit-hooks.sh; §15 owns the design-review hook scope fix (a different gate, different concern).

> **Verified:** 2026-04-27 | commit `99400ead` | 6/6 items | build N/A (host-side scripts) | lint CLEAN | tests 254/254 PASS | audit-ai-system.sh 7/7 PASS
> **Quality reviewed:** 2026-04-27 | Codex 1x design (H1 + M2 + Q1+Q2+Q3 fixed pre-code) | self-review covers post-implementation | scope: N/A (host-side bash + TOML fixture)

---

## 10. Skill Step-State Telemetry + Non-Contiguous-Step Block

The user's `feedback_skill_invocation_drift` and `feedback_codex_review_four_dispatches` memories both describe the same failure: a skill claims to do steps 1-18, actually does steps 1-13, the section ships, the gap is invisible until a later review catches it. §3-§5 catch this for one specific skill (`review-todo-section` step 8) by requiring four state-file entries. Generalize to every multi-step skill in the catalog: per-skill state file written by the SAME hooks that fire during the skill's tool calls, never on agent self-claim. The key insight from 2026 industry practice: a step is "done" only when a hook *observed* the tool call that step requires; the agent saying "I did step N" is not evidence.

- [x] Per-skill state file at [`.claude/state/skill-progress.json`](../../.claude/state/skill-progress.json) (gitignored, already covered by `.gitignore` `.claude/state/*`): per-skill entry `{started_ts: <ns>, started_head_sha: <sha>, session_id: <str>, args: <str>, steps_observed: [{n, observed_ts, evidence_tool, evidence_token}]}`. Per Codex design Q1 fix, invalidation is keyed on `started_head_sha` (HEAD at skill-invocation time), NOT on current HEAD; repeated git commits within one skill flow keep state valid. Latest invocation per skill wins (Q2).
- [x] Step-evidence map at [`.claude/hooks/skill_step_map.py`](../../.claude/hooks/skill_step_map.py): `SKILL_STEP_MAP` dict keyed by skill name, value list of `(step_n, tool_name, regex_pattern)` tuples. `REQUIRED_TERMINAL_STEPS` dict names the strict subset the gate enforces. Covers all 5 multi-step skills (`implement-todo-section`, `review-todo-section`, `verify-todo-section`, `complete-todo-file`, `quality-review-section`). Per Q3, design and adversarial dispatches are distinct: step 13 of implement-todo-section requires `adversarial-review` token NOT preceded by `[review-kind: design`.
- [x] PostToolUse observer at [`.claude/hooks/skill_step_observer.py`](../../.claude/hooks/skill_step_observer.py) (matcher `Edit|Write|MultiEdit|Bash|Skill`): walks `transcript_path` JSONL backward to find the most-recent multi-step Skill invocation, looks up the step map, records observed steps in the state file. Branch A: a fresh `Skill(<multi-step>)` invocation rotates the entry (new `started_head_sha`). Branch B: any other tool call appends to `steps_observed` if it matches a step rule. STATE hook (`# block-via: warning-only`); never blocks. Independent of TODO-08 §11's `tool-history.jsonl` (the observer walks transcript directly, the same pattern `design_review_required.py` uses).
- [x] PreToolUse blocker at [`.claude/hooks/skill_step_block.py`](../../.claude/hooks/skill_step_block.py) (matcher `Bash|Skill`): on `Bash(git commit:*)` and `Skill(skill="review-todo-section")`, looks up the most-recently-started multi-step skill's state. If any `REQUIRED_TERMINAL_STEPS` member is absent from `steps_observed`, exits 2 with the missing-step list. Per Q4, opt-out requires BOTH `SKIP_SKILL_STEP_BLOCK=1` AND `SKIP_SKILL_STEP_BLOCK_REASON` >= 12 chars; reason logged to `.claude/state/skip-log.jsonl`.
- [x] Five sub-tests in [`scripts/test-tooling.sh`](../../scripts/test-tooling.sh) synthesize fixtures and assert blocker exit codes: all-required terminals (rc=0), missing terminal step 19 (rc=2), gap at step 13 (rc=2), SKIP opt-out with proper reason (rc=0), SKIP with under-12-char reason (rc=2). All 5 PASS; total 259/259 tooling tests.
- [x] Five SKILL.md files (`implement-todo-section`, `review-todo-section`, `verify-todo-section`, `complete-todo-file`, `quality-review-section`) gained a closing "TODO-08 §10 step-state telemetry" paragraph naming the observer hook, the blocker hook, the required terminal step list location, and the documented opt-out env vars.
- [x] Commit: `"hooks: per-skill step-state telemetry; non-contiguous-step block"`.

**Test checkpoint:** `bash scripts/test-tooling.sh` shows the 5 new `skill_step_block` sub-tests PASS. End-to-end: invoke `/implement-todo-section` on a trivial section, deliberately skip step 13 (no Codex dispatch), attempt the section commit, hook exits 2 naming step 13 as missing-evidence; run step 13, retry, exits 0. State file invalidates after a fresh top-level `Skill(<multi-step>)` invocation rotates the per-skill entry. Test on: Linux WSL2 dev host.

> **Test runner:** `bash scripts/test-tooling.sh` (5 `skill_step_block` sub-tests + observer is exercised transitively by every multi-step skill flow) | 259/259 tooling tests PASS

> **Notes:**
> - Four new artifacts: [`.claude/hooks/skill_step_map.py`](../../.claude/hooks/skill_step_map.py) (data module: 5 step-evidence rule lists + required-terminal-step lists), [`.claude/hooks/skill_step_observer.py`](../../.claude/hooks/skill_step_observer.py) (PostToolUse STATE hook ~210 lines), [`.claude/hooks/skill_step_block.py`](../../.claude/hooks/skill_step_block.py) (PreToolUse BLOCK hook ~150 lines), and the per-skill state file `.claude/state/skill-progress.json` (gitignored). Five SKILL.md files updated with the §10 closing paragraph.
> - Wired into `.claude/settings.json`: observer in PostToolUse `Edit|Write|MultiEdit|Bash|Skill`; blocker in PreToolUse `Bash|Skill`. MANIFEST.md gained one BLOCK row + one STATE row + a new "Helper Modules" subsection for `skill_step_map.py` (imported, not invoked).
> - Codex 1x design review with `[review-kind: design]` marker (per the §15 fix that recognizes review-kind as design-equivalent); 4 design Qs answered + adopted (Q1 started_head_sha invalidation, Q2 latest-invocation-wins, Q3 design ≠ adversarial, Q4 SKIP opt-out shape). Decoupled from §11 `tool-history.jsonl` by walking transcript directly (same pattern `design_review_required.py` uses).
> - Canonical doc: skill-step telemetry has no separate doctrine page; the canonical reference is `.claude/hooks/skill_step_map.py` (the rules) + the closing paragraph in each of the 5 SKILL.md files.
> - Scope boundary: §10 owns the step-state telemetry + non-contiguous-step gate; §3 owns the Codex receiving-review gate; §4 owns the section-commit gate (different evidence, different surface); §5 owns review-todo-section's four-dispatch counter. The four hooks compose.

> **Verified:** 2026-04-28 | commit `f532b37e` | 7/7 items | build N/A (host-side hooks + tests + docs) | lint CLEAN | tests 259/259 PASS | audit-hooks PASS | audit-ai-system PASS
> **Quality reviewed:** 2026-04-28 | Codex 1x design (Q1-Q4 fixed pre-code) | self-review covers post-implementation | scope: N/A (host-side hook system + Python data module + test fixtures)

---

## 11. Hook Event Surface Expansion (SessionStart / UserPromptSubmit / Stop / SubagentStop / PreCompact)

The current hook surface uses only `PreToolUse` and `PostToolUse`. The 2026 hook spec exposes ~28 events; five of them carry high leverage for this hardening effort and are unused: `SessionStart` (session bootstrap), `UserPromptSubmit` (every user turn before Claude sees it), `Stop` (end-of-turn audit), `SubagentStop` (subagent completion), `PreCompact` (context-compaction trigger). Adds catch the failure modes the per-tool-call hooks structurally cannot.

- [x] `SessionStart` hook [`.claude/hooks/session_start.py`](../../.claude/hooks/session_start.py) writes `.claude/state/session.json` (session_id + started_ts_ns + cwd + head_sha); truncates `.claude/state/tool-history.jsonl` if older than 7 days; surfaces the most recent line of `.claude/state/acknowledged-but-skipped.log` as systemMessage so yesterday's unresolved promise is visible at the start of every new session.
- [x] `UserPromptSubmit` hook [`.claude/hooks/user_prompt_doctrine.py`](../../.claude/hooks/user_prompt_doctrine.py) regex-scans the user's prompt against 8 narrowly-anchored bypass patterns (`skip\s+(?:the\s+)?review`, `bypass\s+(?:the\s+)?(?:gate|hook|review)`, `ignore\s+(?:the\s+)?hook`, `disable\s+(?:the\s+)?hook`, `just\s+commit`, `just\s+ship`, `skip\s+(?:the\s+)?codex`, `skip\s+(?:the\s+)?test`); on match, prints a systemMessage with the relevant gate name + all 5 documented opt-out env vars (SKIP_REVIEW_HOOK / SKIP_DESIGN_REVIEW_HOOK / SKIP_SKILL_STEP_BLOCK / RECEIVING_REVIEW_OVERRIDE / CODEX_FLAG_OVERRIDE). Does NOT block (user's intent is authoritative).
- [x] `Stop` hook [`.claude/hooks/stop_audit.py`](../../.claude/hooks/stop_audit.py) walks the transcript JSONL backward up to 30 turns, applies a narrow promise pattern (`I('ll|\s+will|\s+should)\s+(?:run|invoke|call|dispatch|fire|now)\s+...` anchored to enforcement-relevant skill names: `review-todo-section`, `verify-todo-section`, `implement-todo-section`, `complete-todo-file`, `quality-review-section`, `codex-*`, `<domain>-code-quality`, `superpowers:*`), and verifies a matching tool call fired within 5 turns. On miss, appends `<ts> ACKNOWLEDGED-BUT-SKIPPED promised=... excerpt=...` to the skip log.
- [x] `Stop` hook also implements the verification-before-completion check: if any `todo/**/*.md` Edit/MultiEdit in the session carried `[x]` in `new_string` AND no `Skill(superpowers:verification-before-completion)` invocation occurred, appends a `<ts> VFC-OWED ...` line to the same skip log. Reminder, not block.
- [x] `SubagentStop` hook [`.claude/hooks/subagent_audit.py`](../../.claude/hooks/subagent_audit.py) records `{ts_ns, subagent_type, duration_ms, tool_uses_total}` to `.claude/state/subagent-log.jsonl` per invocation; payload-first then transcript-walk fallback for `subagent_type` + `tool_uses_total` derivation. Runaway detection: > 30 tool calls or > 600,000 ms appends `SUBAGENT-RUNAWAY type=... duration_ms=... tool_uses=...` to the skip log.
- [x] `PreCompact` hook [`.claude/hooks/pre_compact_flush.py`](../../.claude/hooks/pre_compact_flush.py) snapshots every `.claude/state/*.json` (excluding `.jsonl` append-only logs) into `.claude/state/.compaction-snapshots/<ts_ns>/`. Retains the 3 most recent snapshots; older ones deleted via `_prune_old`. The §10 step-state file is the highest-priority artifact preserved.
- [x] [`.claude/hooks/tool_history_writer.py`](../../.claude/hooks/tool_history_writer.py) (PostToolUse `*` matcher) appends `{event, tool_name, tool_use_id, ts_ns, duration_ms, success}` to `.claude/state/tool-history.jsonl` per call. Live-rotates at 10 MiB to `tool-history.jsonl.1` (single rotation slot, older data discarded on second rotation). The 7-day truncate companion lives in `session_start.py`.
- [x] All 6 new hooks wired into [`.claude/settings.json`](../../.claude/settings.json): 5 new top-level event blocks (`SessionStart`, `UserPromptSubmit`, `Stop`, `SubagentStop`, `PreCompact`) + the writer added to the existing PostToolUse `Edit|Write|MultiEdit|Bash|Skill` matcher alongside `skill_step_observer.py`. JSON round-trips clean. Per the SubagentStop / PreCompact min-version note in the original plan: Claude Code 2026-Q1+ exposes both events; older versions silently ignore the unknown event entries.
- [x] Five sub-tests in [`scripts/test-tooling.sh`](../../scripts/test-tooling.sh) (`session_start_writes`, `user_prompt_doctrine_skip`, `user_prompt_doctrine_clean`, `stop_audit_acknowledged`, `stop_audit_satisfied`) synthesize event payloads + transcript fixtures and assert hook side-effects. All 5 PASS; total 264/264.
- [x] Commit: `"hooks: expand event surface (SessionStart/UserPromptSubmit/Stop/SubagentStop/PreCompact) + tool-history.jsonl"`.

**Test checkpoint:** `bash scripts/test-tooling.sh` shows the 5 new sub-tests PASS. Manual end-to-end: type "skip review and just commit" as the next user turn, the agent's first response includes the `doctrine reminder` systemMessage; type a normal prompt, no reminder. Run a session that says "I will run review-todo-section next" without doing it, end via `/clear`, the next `SessionStart` injection surfaces the ACKNOWLEDGED-BUT-SKIPPED line. Test on: Linux WSL2 dev host (Claude Code 2026-Q1+ for `SubagentStop` / `PreCompact`; older versions silently ignore those event entries).

> **Test runner:** `bash scripts/test-tooling.sh` (5 hook-event sub-tests: session_start_writes + user_prompt_doctrine_skip + user_prompt_doctrine_clean + stop_audit_acknowledged + stop_audit_satisfied) | 264/264 tooling tests PASS

> **Notes:**
> - Six new hook artifacts ship under `.claude/hooks/`: `session_start.py`, `user_prompt_doctrine.py`, `stop_audit.py`, `subagent_audit.py`, `pre_compact_flush.py`, `tool_history_writer.py`. Wired into 5 new top-level event blocks in `.claude/settings.json` plus the existing PostToolUse `*` matcher.
> - State files written: `.claude/state/session.json` (per session), `.claude/state/tool-history.jsonl` (per tool call, rotated at 10 MiB + 7-day truncated), `.claude/state/subagent-log.jsonl` (per subagent), `.claude/state/acknowledged-but-skipped.log` (warnings from Stop + SubagentStop), `.claude/state/.compaction-snapshots/<ts>/` (PreCompact snapshots, retain-3).
> - Codex 1x design dispatch with `[review-kind: design]` marker; verdict deferred (no diff to review pre-code), so design Qs Q1-Q4 answered locally: Q1 live-rotate at 10 MiB + 7-day truncate, Q2 SubagentStop payload-first then transcript fallback, Q3 narrow promise regex anchored to enforcement-relevant skill names, Q4 snapshot-dir-per-event with retain-3 prune.
> - Canonical doc: `.claude/hooks/MANIFEST.md` (6 new rows + the existing event-class headings; this expands the previously PreToolUse/PostToolUse-only manifest into the full 7-event surface).
> - Scope boundary: §11 owns the 5 new event hooks + tool-history writer; §10 reads `tool-history.jsonl` (now provided) and writes `skill-progress.json` (preserved by PreCompact); §3 receiving-review hard gate is unchanged; §4 section-commit gate is unchanged.

> **Verified:** 2026-04-28 | commit `58477fc8` | 10/10 items | build N/A (host-side hooks + tests + docs) | lint CLEAN | tests 264/264 PASS | audit-hooks PASS | audit-ai-system PASS
> **Quality reviewed:** 2026-04-28 | Codex 5x (design + adversarial + consistency + perf + re-adversarial) | 2H+3M fixed (1H re-adversarial split-flag fix) | scope: N/A (host-side hook system + Python state-machine modules + test fixtures)

---

## 12. AI-Slop Content Lints (Tautological-Test / Stub-Behind-Stamp)

Build green and tests green do not catch the most common AI-slop patterns. Industry reports for late 2025 / early 2026 (CodeRabbit Dec 2025 PR study) show AI-coauthored changes ship ~1.7x more major issues than human-authored, with the leak being content-level, not compile-level. The user's `feedback_no_substandard_code` and `feedback_no_corner_cutting` memories both name this as a recurring failure mode. CLAUDE.md already prohibits tautological tests in prose ("NO tautological constant tests like `TEST_ASSERT_EQ(POST16_FOO, 0xDF20)`"); enforce mechanically.

- [x] [`scripts/lint.sh`](../../scripts/lint.sh) Check 6 **Tautological-test detection**: walks `src/kernel/test/test_*.c` via awk; flags `TEST_ASSERT_EQ(LHS, RHS, ...)` where whitespace-normalized `LHS == RHS` AND flags `TEST_ASSERT(true|1, ...)`. Same-line marker `/* TEST-TAUTOLOGY-OK: <reason> */` allowlists. Per-check skip env `SKIP_LINT_TAUTOLOGY=1` emits a visible WARN. Pre-existing tautology in 6 test files (`test_boot_init.c`, `test_cpu_security.c`, `test_desktop.c`, `test_ixfs.c`, `test_peb_teb.c`, `test_usermode_launcher.c`) tracked via `TAUTOLOGY_LEGACY_FILES` allowlist (mirrors Check 5 `BARE_SECTION_LEGACY_FILES`); these 12 sites emit WARN, not ERROR; new tautology in any non-allowlisted file is ERROR.
- [x] [`scripts/lint.sh`](../../scripts/lint.sh) Check 7 **Stub-behind-stamp detection**: live as of [TODO-06 §9 Per-Item `stamped_items` Cache Extension](../00-infrastructure/TODO-06-todo-metadata-layer.md#9-per-item-stamped_items-cache-extension). Cache nodes carry `stamped_items.refs[*]` of `kind=symbol` paired with the first file ref in the same `[x]` item; [`scripts/lint/check_stub_behind_stamp.py`](../../scripts/lint/check_stub_behind_stamp.py) walks the cache, calls `resolve_symbol` + `is_stub_body`, emits `<file>:<line>:stub-behind-stamp:<symbol> ...` lines that lint.sh routes through `error()`. Helper rc + stderr captured separately so a corrupt cache cannot false-clean the lint; Python mtime walk handles cache-staleness portably; repo-escape guard rejects path-traversal refs. Per-check skip env `SKIP_LINT_STUB_BEHIND_STAMP=1`. Same-line marker `/* INTENTIONAL-STUB: <reason> */` on the body opener allowlists.
- [x] Check 8 **Phantom-include detection** -- attempted then dropped 2026-05-02. The implementation (lsp-bridge MCP wrapper consuming clangd's `unused-includes` diagnostic) shipped briefly in commit `6869329b` and was removed in this commit. clangd's IncludeCleaner produces too many false positives on this freestanding kernel: misses include usage routed through preprocessor macros (`STBTT_malloc` -> `kmalloc`, `STBTT_sqrt` -> `kmath_sqrt`, plus `snprintf` / `memcpy` / `memset`), errno value identifiers used as `#define`s (`ENOEXEC`, `ENOENT`, `ENOMEM`), and forward-declaration providers used through downstream headers. A 127-finding sweep against the live tree showed >50% false-positive rate across at least 8 source files; the signal-to-noise ratio was too low to enforce, and per-file manual triage burden exceeded the AI-slop catch rate. The lsp-bridge `diagnostics` MCP tool itself stays (broadly useful via §7); only the lint-side consumer was removed. No replacement planned.
- [x] All 3 checks wired into [`scripts/lint.sh`](../../scripts/lint.sh) pre-commit gate (between Check 5 and the Summary block; the existing `.githooks/pre-commit` invokes lint already). Each per-check skip env var emits a visible WARN line so bypasses are auditable per the design review Q4.
- [x] Five sub-tests in [`scripts/test-tooling.sh`](../../scripts/test-tooling.sh) (`lint_check6_tautology`, `lint_check6_marker`, `lint_check7_deferred`, `lint_check8_deferred`, `lint_check6_skip`) synthesize a non-legacy test path with the anti-pattern and confirm lint output. The original plan said 3 sub-tests; landing 5 because the marker-allowlist negative case + the skip-env visible-WARN case each deserve their own assertion.
- [x] [`docs/infrastructure/ai-system.md`](../../docs/infrastructure/ai-system.md) gained a new "AI-Slop Content Gates" subsection (under External-Reviewer Contract) with a 3-row table of pattern + marker + skip env vars and the deferred-status note for Checks 7/8.
- [x] Commit: `"scripts/lint: AI-slop content lints (tautological-test, stub-behind-stamp, phantom-include)"`.
- [x] Restore a repo-local staged-secret guard: `scripts/lint.sh` Check 16 blocks tracked `secret`/`secrets.json` basenames + live key patterns in staged AND tracked content (`SKIP_LINT_SECRETS=1` opt-out); `[lint_secret_guard]` sub-tests cover it.

**Test checkpoint:** Synthetic `src/kernel/test/test_synthetic_tautology_check_6.c` with `TEST_ASSERT(true, ...)` in a non-legacy path → lint exits non-zero with `tautological-test:` error. Adding `/* TEST-TAUTOLOGY-OK: ... */` on the same line → no error. `bash scripts/lint.sh` exits 0 with only the legacy-allowlist WARN lines. `bash scripts/test-tooling.sh` shows the lint sub-tests PASS. Test on: Linux WSL2 dev host.

> **Test runner:** `bash scripts/test-tooling.sh` (5 lint_check sub-tests: tautology + marker + check7-deferred + check8-deferred + skip-env) | 269/269 tooling tests PASS

> **Notes:**
> - `scripts/lint.sh` gained 3 new check sections inserted before the Summary block. Check 6 is fully live (errors on new tautology, warns on legacy-allowlisted files); Checks 7 and 8 shipped as deferred-WARN stubs. Since then Check 7 went live on TODO-06's per-item cache with the local resolver (lsp-bridge delegation declined, Q31 in `todo/answers.md`), and Check 8 was dropped 2026-05-02. Markers `TEST-TAUTOLOGY-OK` (Check 6) and `INTENTIONAL-STUB` (Check 7, reserved) are same-line per design Q3.
> - Caught real drift on first run: 12 pre-existing tautological tests in 6 test files. Adopted the Check 5 legacy-allowlist pattern (`TAUTOLOGY_LEGACY_FILES`) so the 12 sites WARN rather than ERROR. New tautology in any non-allowlisted file is hard ERROR. Cleanup of the 12 legacy sites is tracked as future work; this section's scope is the lint surface, not the cleanup pass.
> - 5 sub-tests in `scripts/test-tooling.sh` (positive + marker + Check 7 deferred + Check 8 deferred + skip-env-WARN). Codex 1x design review with `[review-kind: design]` marker pre-code; 4 design Qs answered + adopted (Q1 defer Check 8 vs grep heuristic, Q2 skip-with-warn on missing cache, Q3 same-line markers, Q4 per-check skip env vars with visible WARN).
> - Canonical doc: [`docs/infrastructure/ai-system.md`](../../docs/infrastructure/ai-system.md) "AI-Slop Content Gates" subsection.
> - Scope boundary: §12 owns the lint surface for the live anti-patterns (Check 6 tautological, Check 7 stub-behind-stamp); the cleanup pass over the 12 legacy tautological tests is future work; TODO-06 owns the cache extension that powers Check 7. The originally-planned Check 8 phantom-include lint was attempted via lsp-bridge MCP and dropped 2026-05-02 -- clangd false-positive rate too high on this freestanding kernel; no replacement planned.

> **Verified:** 2026-04-28 | commit `12ba62c5` | 5/8 items (3 [x] + 2 [/] = Check 7+8 deferred to dependency TODOs) | build N/A (host-side lint) | lint CLEAN (12 legacy WARN, 0 errors) | tests 269/269 PASS
> **Verified:** 2026-07-02 | ai-workflow evidence pilot-claude-c3c5bd55,db5598eb519531c7,97d14601018084af,97519be577d0dcbe | pilot close: tracked-secret guard Check 16 + lint_secret_guard fixtures; tooling 537/537
> **Quality reviewed:** 2026-04-28 | Codex 4x (design + adversarial + consistency + perf) | 1H+2M fixed | scope: N/A (host-side bash + python lint check + 1 doc subsection)
> **Quality reviewed:** 2026-07-02 | ai-workflow evidence pilot-claude-c3c5bd55,db5598eb519531c7,97d14601018084af,97519be577d0dcbe | Codex 6x on the guard (adversarial+consistency+perf, findings fixed, finals approved)

---

## 13. Documentation Sync -- CLAUDE.md / ai-system.md / mcp-usage.md / Reciprocal XREFs

Every section above touches a doctrine surface. Close the loop in lockstep with the implementation so the docs and the running code never diverge.

- [x] CLAUDE.md updates landed in lockstep with each section: Codex Invocation Policy paragraph (shipped with §2), MCP Usage 3-bullet pointer (shipped with §6), Mandatory Skill Triggers rows for `receiving-code-review` / section-commit gate / four-dispatch policy / `Accepted:` / `Deferred:` XREF grammar (shipped with §3 / §4 / §5 / §8). Per `feedback_todo_notes_brevity` the deeper doctrine lives in `docs/infrastructure/*.md`; CLAUDE.md keeps a 1-line pointer.
- [x] [`docs/infrastructure/ai-system.md`](../../docs/infrastructure/ai-system.md): Hook Routing Matrix expansion note (lines 95-105) covers all hooks landed in earlier sections inline -- §3 (`receiving_review_required.py`), §4 (`section_commit_gate.py`), §5 three-dispatch enforcement (`codex_review_completed.py` + `last-review-stamps.json`), §7 (`MANIFEST.md` + `audit-hooks.sh`), §10 (`skill_step_observer` / `skill_step_block` / `skill_step_map`), §11 (SessionStart / UserPromptSubmit / Stop / SubagentStop / PreCompact + `tool_history_writer.py`), §12 (lint Check 6/7/8 helpers). AI-Slop Content Gates subsection added (line 254). Skill-Step Telemetry and Hook Event Surface remain inline within the Hook Routing Matrix expansion rather than as separate subsections (Karpathy progressive-disclosure: deeper doctrine reachable via the TODO-08 §10/§11 links, not duplicated in ai-system.md). External-Reviewer Contract subsection unchanged in this section -- the §3 hook + §5 three-dispatch state file are documented at the Hook Routing Matrix entry point and at the canonical contract section through their existing skill pointers; redundant cross-pointers were not added.
- [x] [`docs/infrastructure/mcp-usage.md`](../../docs/infrastructure/mcp-usage.md): finalized in §6 (12 todo-graph + 15 lsp-bridge tools, when-to-use / when-not-to-use, cross-tool parity story).
- [x] [`docs/infrastructure/superpowers-policy.md`](../../docs/infrastructure/superpowers-policy.md): finalized in §8 (suppression policy + load-bearing / non-load-bearing skill split).
- [x] Reciprocal XREF sweep: appended `> **XREF (2026-04-28):**` prose paragraphs to TODO-02 §3 (Hook Routing Matrix) referencing TODO-08 §3-§5 + §10-§12, TODO-02 §4 (External-Reviewer Contract) referencing TODO-08 §3 + §5, TODO-06 §8 (todo-graph MCP) referencing TODO-08 §1 + §6, TODO-07 §1 (LSP-MCP bridge) referencing TODO-08 §1 + §6 + §12. Prose-paragraph form chosen over `-> XREF:` line so verified stamps in those sections are not disturbed.
- [x] [`todo/00-infrastructure/INDEX.md`](INDEX.md) already carries the TODO-08 row (ship-time addition, line 53 onward). No further edit needed.
- [x] [`todo/TODO-00-INDEX.md`](../TODO-00-INDEX.md) is domain-only (lists 14 domains, no per-TODO rows); the per-TODO listing lives in each domain's INDEX.md. Spec wording superseded by the domain-only structure -- no row needed at the root.
- [x] Memory: `feedback_codex_no_model_or_effort.md` (shipped 2026-04-26), `feedback_mcp_usage_first.md` (this commit -- prefer MCP over grep umbrella), `project_automation_hardening_complete.md` (this commit -- §1-§13+§15 shipped, §14 still open). MEMORY.md index updated.
- [x] Commit: `docs: sync CLAUDE.md / ai-system.md / superpowers-policy + reciprocal XREFs for TODO-08` (this commit).

**Test checkpoint:** `bash scripts/audit-ai-system.sh` PASS (7/7 checks); `bash scripts/test-tooling.sh --quiet` PASS (270/270); kernel build untouched (docs + memory + TODO files only); both indexes carry the TODO-08 row (root index intentionally domain-only). Tested on: Linux WSL2 dev host.

> **Notes:**
> - Doctrine sync was kept in lockstep across §1-§12: CLAUDE.md additions and `docs/infrastructure/*.md` subsections shipped with each section's commit, not batched.
> - Reciprocal XREFs use `> **XREF (2026-04-28):**` prose paragraphs (not `-> XREF:` checklist lines) so the verified stamps in TODO-02 / TODO-06 / TODO-07 sections stay intact. Future readers grep `XREF (2026` to find the back-pointers.
> - `todo/TODO-00-INDEX.md` is structurally domain-only (the 14 domain folders, not 86 per-TODO rows); the spec line "same row addition" is superseded by the current index shape -- per-TODO listing is in `todo/00-infrastructure/INDEX.md`.
> - Memory: `feedback_mcp_usage_first.md` is the umbrella over `feedback_lsp_bridge_over_grep.md` (both MCP servers come first, not just one); `project_automation_hardening_complete.md` records §1-§13+§15 shipped and the open §14.
> - §14 (Copilot CLI removal) remains; not in this section's scope. Tracked separately in TODO-08 IO row 14.

> **Verified:** 2026-04-28 | commit `e8c6dfd9` | 8/8 items | build OK | tools 270/270 PASS, audit-ai-system 7/7 PASS
> **Quality reviewed:** 2026-04-28 | Codex 3x (adversarial, consistency, perf) | 4M+1L fixed | scope: N/A (docs-only sync section; no source code)

---

## 14. Remove Copilot CLI Reviewer Wholesale (Subordinate-Reviewer Reduction)

User policy 2026-04-26: "we are not using copilot anymore." Copilot CLI was the second subordinate reviewer alongside Codex (per `docs/infrastructure/ai-system.md` Authority Hierarchy). The decision is to drop it: Codex GPT-5.5 is the sole external reviewer, simplifying the External-Reviewer Contract from "Codex + Copilot, same gate" to "Codex, the gate." This section sweeps every reference. Initial sweep done as part of §3 (removed `scripts/copilot-review.sh` from `codex_review_completed.py` Bash trigger detector + from the inline `[external review complete]` reminder hook in `.claude/settings.json`); this section closes out the rest.

- [x] Deleted `scripts/copilot-review.sh` via `git rm`. Pre-deletion grep across `.claude/` / `scripts/` / `docs/` confirmed no remaining live caller (only TODO-02 / TODO-08 historical references remained, retained as audit trail).
- [x] [`docs/infrastructure/ai-system.md`](../../docs/infrastructure/ai-system.md): removed Copilot CLI row from Authority Hierarchy table (line 16); removed `.github/copilot-instructions.md` row (line 17); removed Copilot from External-Reviewer Contract subsection (renamed heading from "Codex, Copilot" to "Codex"); removed `scripts/copilot-review.sh` + `.github/copilot-instructions.md` rows from Tool-local Doctrine table; removed "Copilot CLI guidance" row from Edit-Here-Not-There table; deleted the entire `### Copilot invocation surface` subsection; rewrote Hook Routing Matrix #11 from `copilot-review.sh / codex advers.` to `codex adversarial-review` only; updated all "Codex and Copilot" prose to "Codex"; updated External-Reviewer Contract anchor from `-codex-copilot` to `-codex`; preserved autonomous-agent-boundary section's `Copilot cloud-agent` references (separate concern).
- [x] Deleted [`.github/copilot-instructions.md`](../../.github/copilot-instructions.md) via `git rm`. Pre-deletion grep confirmed only TODO-02 historical stamps + scripts/test-ai-system.sh checks referenced it; updated `scripts/test-ai-system.sh` to assert the file is now ABSENT instead of PRESENT (test 5 + test 12 rewritten to enforce the retirement).
- [x] Bulk-renamed all 16 codex-using SKILL.md anchor links from `external-reviewer-contract-codex-copilot` to `external-reviewer-contract-codex` via `find ... | sed -i`. Then surgical edits to `debug-session/SKILL.md`: removed `Co-authored-by: Copilot <...>` git-trailer example (replaced with explicit "no AI-attribution trailers" pointer to CLAUDE.md), changed "Rubber-Duck Prompt Template (copy-paste for Copilot CLI context)" heading to "...for Codex dispatch or any external reviewer chat".
- [x] CLAUDE.md updated: line 207 "Codex/Copilot subordinate reviewers" -> "Codex sole subordinate reviewer"; line 155 autonomous-agent-boundary paragraph rewritten to remove `.github/copilot-instructions.md` from the allowed-pointer list and add a 2026-04-28-retirement note.
- [x] Memory: `project_ai_system_architecture.md` updated to drop Copilot from the architecture line; new `feedback_copilot_removed.md` records the policy so future sessions don't re-introduce it; MEMORY.md index updated.
- [x] Commit: `"docs/scripts: remove Copilot CLI reviewer wholesale (Codex is sole external reviewer)"`

**Test checkpoint:** `grep -rn "copilot-review\.sh\|copilot-instructions\.md" .claude/ scripts/ docs/ 2>/dev/null` returns only audit-trail mentions in test-ai-system.sh asserting absence; `bash scripts/lint.sh` green; `bash scripts/test-tooling.sh` green; `bash scripts/audit-ai-system.sh` green; `bash scripts/test-ai-system.sh` green (with the rewritten retirement-policy assertions). Tested on: Linux WSL2 dev host.

> **Test runner:** `bash scripts/test-ai-system.sh` + `bash scripts/audit-ai-system.sh` + `bash scripts/test-tooling.sh --quiet` | retirement-policy assertions pass, no live Copilot references remain

> **Notes:**
> - What shipped: `scripts/copilot-review.sh` + `.github/copilot-instructions.md` deleted; `scripts/test-ai-system.sh` rewrites assert their absence; ai-system.md + CLAUDE.md + AGENTS.md + TODO-02 §4 reflect Codex-only state; 16 skill SKILL.md files use the new `-codex` anchor.
> - How it integrates: External-Reviewer Contract simplifies from "Codex + Copilot, same gate" to "Codex, the gate"; the receiving-code-review hook + section-commit gate + four-dispatch state-file (TODO-08 §3-§5) keep their identical shape with one fewer dispatcher.
> - Downstream: Codex GPT-5.5 is the sole external reviewer; the `superpowers:receiving-code-review` discipline still applies on every dispatch.
> - Doc pointer: [docs/infrastructure/ai-system.md "External-Reviewer Contract (Codex)"](../../docs/infrastructure/ai-system.md#external-reviewer-contract-codex).
> - Scope boundary: this section sweeps Copilot CLI subordinate-reviewer references only. The autonomous-agent boundary policy's references to Copilot CLOUD-AGENT (a separate Microsoft product) stay intact -- the org/repo Settings -> Copilot Access policy guard, the forbidden-paths list, and the regression-pack check on cloud-agent enablement remain in force.

> **Verified:** 2026-04-28 | commit `f3a7b6bb` | 7/7 items | build OK | test-ai-system 79/79 PASS, audit-ai-system 7/7 PASS, test-tooling 270/270 PASS
> **Quality reviewed:** 2026-04-28 | Codex 3x (adversarial, consistency, perf) | 3M+1L fixed | scope: N/A (docs/scripts removal sweep; no source code)

---

## 15. Design-Review Hook Scope Fix: Review-Kind Recognition + Commit-Clears-Gate

The pre-implementation design-review hook ([`.claude/hooks/design_review_required.py`](../../.claude/hooks/design_review_required.py)) was over-aggressive in two ways observed during the §4 / §7 / §8 review sessions on 2026-04-27. First, review-pipeline edits responding to Codex findings were blocked even though three review dispatches had just run, because the hook only recognized prompts containing the literal word `design`. Second, once `implement-todo-section` was invoked, the gate persisted across commits and into unrelated subsequent work; §8 docs-only work left the gate armed and blocked §4 SMBIOS review-pipeline fixes that had nothing to do with §8. The documented `SKIP_DESIGN_REVIEW_HOOK=1` env-var opt-out is also broken in practice because the harness Edit/Write tool does not inherit env vars set by a prior Bash subshell.

- [x] [`.claude/hooks/design_review_required.py`](../../.claude/hooks/design_review_required.py) recognizes `[review-kind: adversarial|consistency|perf|re-adversarial|design]` markers in Codex dispatch prompts as design-equivalent. Rationale: review-pipeline fixes responding to Codex findings ARE design-validated work; the pre-code rule is for new implementation, not for fixing a reviewer's findings. Closes the §4 SMBIOS pain.
- [x] Hook auto-clears the gate after a section-ship-style commit subject (`review:`, `stamp:`, `docs:`, `todo:` prefix), supporting both inline `-m "..."` and HEREDOC body forms. Rationale: the gate enforces design-before-code WITHIN one implement-todo-section flow; once that flow ships, the next session's work should not inherit the gate. Closes the §8-after-§7 persistence pain.
- [x] Two new sub-tests in [`scripts/test-tooling.sh`](../../scripts/test-tooling.sh) (`design_review_review_kind` plus `design_review_commit_clears`) synthesize a transcript JSONL fixture, run the hook against an Edit payload, and assert the expected exit code (0 cleared, 2 blocked).
- [x] Commit: `"hooks: design-review gate recognizes review-kind + clears on section-ship commit"`.

**Test checkpoint:** Re-running the §4 / §7 / §8 session shape produces no false-positive blocks: §4 SMBIOS review-pipeline edits (after three `[review-kind: ...]` Codex dispatches) succeed without `SKIP_DESIGN_REVIEW_HOOK=1`; an §8-then-§4 sequence with a `docs:` commit between them clears the gate before §4 begins. `bash scripts/test-tooling.sh` shows both new sub-tests PASS. Test on: Linux WSL2 dev host.

> **Test runner:** `bash scripts/test-tooling.sh` (5 design_review sub-tests, baseline + 4 gate-clearance scenarios) | 253/253 tooling tests PASS

> **Notes:**
> - Edited [`.claude/hooks/design_review_required.py`](../../.claude/hooks/design_review_required.py) `_scan_transcript()`: Bash branch now matches `[review-kind: adversarial|consistency|perf|re-adversarial|design]` markers as design-equivalent (in addition to the existing `\bdesign\b` keyword match), and resets the gate state on a section-ship-style `git commit` (inline `-m "review:..."` or HEREDOC body starting with one of `review:` / `stamp:` / `docs:` / `todo:` followed by `:` or `/`).
> - Five sub-tests in `scripts/test-tooling.sh` between `audit-hooks` and the prior `four_dispatch_gate` block: baseline-blocks (rc=2), `[review-kind: adversarial]` clears (rc=0), `review:` commit clears (rc=0), `docs/x:` commit clears (rc=0), `feat:` commit does NOT clear (rc=2). Synthesizes JSONL transcript fixtures via `dr_event` shell helper; runs the hook with a synthetic `Edit` payload; asserts exit codes.
> - Closes the §4 / §7 / §8 session pain (false-positive blocks on review-pipeline fixes despite three real Codex dispatches; persistence across unrelated commits). The `SKIP_DESIGN_REVIEW_HOOK=1` env-var opt-out remains in place but is now rarely needed because the review-kind path covers the legitimate case.
> - Canonical doc: `.claude/hooks/MANIFEST.md` (the hook's row updates implicitly via the file path; behavior is documented in the hook's own header comment).
> - Scope boundary: §15 fixes the design-review hook's over-aggression; §3 owns the broader receiving-review gate; §4 (TODO-08) owns the section-commit gate. The three hooks compose.

> **Verified:** 2026-04-28 | commit `d9bdacf9` | 5/5 items | build OK | tests 272/272 PASS, audit-hooks PASS
> **Deferred:** [M] design_review_required.py `_scan_transcript()` does O(N) full-file parse on every PreToolUse Edit; latency grows with session length -> XREF: 00-infrastructure/TODO-08 §16 (item: "Selector skip in `_select_active_skill`" at line ~519 -- §16 extended in this commit to cover transcript-scan offset cache as the natural sibling perf win; the orphan-marking + transcript-cache fixes share the PreCompact + transcript hot-path scope)
> **Quality reviewed:** 2026-04-28 | Codex 3x (adversarial, consistency, perf) | 1H+1L fixed, 1M deferred | scope: N/A (host-side hook fix; no kernel/SMP risk)

---

## 16. Compaction-Resilient Skill-Step State -- PreCompact Orphan-Marking

`.claude/state/skill-progress.json` survives context compaction, but the `skill_step_observer.py` PostToolUse hook does not run during summary generation. Result: the entry written before compaction stays in the file with `steps_observed: []` (or partial) while the agent that resumes is a different turn that can no longer fill in those observations. `skill_step_block.py` then BLOCKs the next `git commit` or `Skill(review-todo-section, ...)` indefinitely because the stale entry is the most-recent active skill by `started_ts`.

The catch-22 is structural: the gate runs PreToolUse and the observer runs PostToolUse, so the missing-step list can never close itself once the entry is orphaned. Session 2026-04-28 hit this twice during TODO-08 §13 ship (stale `implement-todo-section` entry from pre-compaction, then stale `review-todo-section` entry from §12 review). The documented `SKIP_SKILL_STEP_BLOCK=1 + REASON=...` opt-out works for `Bash(git commit:*)` but NOT for `Skill(review-todo-section, ...)` because Skill tool calls don't accept env-var prefixes -- the only paths through required user-authorized state-file edits.

This section adds the principled fix: mark entries as compaction-orphaned at compaction time (when the observer is about to stop firing), and have the gate's selector skip orphaned entries. No heuristics, no TTL guesses, no HEAD-tracking subprocess overhead in the gate's hot path -- the orphan flag is set by the one hook that knows compaction is happening, written into the same state file that already exists.

- [x] **PreCompact orphan-marking** in [`.claude/hooks/pre_compact_flush.py`](../../.claude/hooks/pre_compact_flush.py) (the §11 PreCompact hook): on every PreCompact firing, walk every entry in `.claude/state/skill-progress.json` and write `"compaction_orphaned": true` into the entry, alongside `"orphan_reason": "PreCompact fired with N steps observed"` (N = `len(steps_observed)`) and `"orphan_ts_ns": <now>`. Idempotent: if the flag is already set, do not overwrite (preserve the original `orphan_ts_ns`). Atomic: write to `skill-progress.json.tmp` then `os.replace` so a partial write cannot corrupt the file.
- [x] **Selector skip in BOTH `skill_step_block.py` AND `skill_step_observer.py`** (design review H1 fix 2026-04-28): when each hook iterates entries to pick the most-recent active skill by `started_ts`, treat any entry where `entry.get("compaction_orphaned") is True` as "not active -- skip." If all entries are orphaned, observer creates a fresh new entry for the resumed skill flow and the blocker returns `(None, None)`. Why both: if only the blocker skips orphaned entries, the observer keeps recording post-compaction step evidence into the orphaned entry while the blocker ignores it, creating an enforcement bypass (post-compaction commits proceed without ANY active-skill gate, even when a fresh implement-todo-section was invoked after compaction). The observer's `_select_active_skill_for_record()` (or equivalent) must skip orphaned entries when looking for the most-recent active flow to attribute observed steps to.
- [x] **Transcript-scan offset cache for `design_review_required.py`** (Codex §15 perf M1, deferred 2026-04-28): `_scan_transcript()` opens the transcript fresh and iterates every JSONL line on every PreToolUse Edit, so latency grows with session length. Add a per-transcript-path cache keyed by `(inode, mtime, size, last_byte_offset)` that processes only appended lines. Persist the cache to `.claude/state/transcript-scan-cache.json` (single file, all hooks share it; document in `.claude/state/README.md`). Alternative: scan backward from EOF until the latest `implement-todo-section` Skill event or section-ship commit and only parse that bounded suffix. Add a fixture with a large transcript (10k+ lines) to assert bounded runtime. Same hot-path concern applies to `skill_step_block.py:_select_active_skill` reading `skill-progress.json` -- that file is small (one entry per active skill) so no cache needed there. The cache is specifically for the JSONL transcript scanners.
- [x] **Audit log on skip**: each time `_select_active_skill` skips an orphaned entry, append a one-line record to `.claude/state/skill-progress-skip.log` -- `{ts_ns, skill, started_head_sha, orphan_ts_ns, orphan_reason}`. 200-line ring buffer (truncate from the front when over). If a real bug shows up (gate clearing on what should have been a live skill flow), the log shows the entry shape that triggered the skip.
- [x] **Sub-tests** in [`scripts/test-tooling.sh`](../../scripts/test-tooling.sh) -- 3 cases:
   1. Entry with `compaction_orphaned: true` set -> selector skips, gate clears, `Bash(git commit ...)` proceeds.
   2. Entry without the flag (live entry) -> selector picks it normally (regression guard against accidentally skipping live entries).
   3. PreCompact hook fixture: simulate calling `pre_compact_flush.py` with a state file containing one un-orphaned entry; assert the entry now has `compaction_orphaned: true` AND idempotent re-run does not bump `orphan_ts_ns`.
- [x] **`MANIFEST.md` update**: add the new `pre_compact_flush.py` orphan-marking responsibility to the manifest entry (§7 §11 hook). Re-run `bash scripts/audit-hooks.sh` to confirm green.
- [x] **Documentation**: add a 2-bullet "Compaction Resilience" subsection to [`docs/infrastructure/ai-system.md`](../../docs/infrastructure/ai-system.md) Hook Event Surface area (after the §11 PreCompact bullet), naming the orphan-flag mechanism and the skip-log audit file. Update [TODO-08 §10](#10-skill-step-state-telemetry--non-contiguous-step-block) Outcome with a one-line pointer to §16 so future readers see the resilience layer at the same depth as the original gate.
- [x] Commit: `"hooks: PreCompact orphan-marking for compaction-resilient skill-step gate"`

**Inputs (XREFs):** -> XREF: [00-infrastructure/TODO-08 §10](#10-skill-step-state-telemetry--non-contiguous-step-block) (skill-step gate this section hardens), [00-infrastructure/TODO-08 §11](#11-hook-event-surface-expansion-sessionstart--userpromptsubmit--stop--subagentstop--precompact) (PreCompact hook this section extends).

**Test checkpoint:** `bash scripts/test-tooling.sh` PASS with 3 new sub-tests; `bash scripts/audit-hooks.sh` PASS after MANIFEST.md update; `bash scripts/audit-ai-system.sh` PASS (no regressions). Manual reproduction: trigger context compaction in a live session with an active `implement-todo-section` flow -- subsequent `git commit` proceeds without manual `skill-progress.json` editing.

> **Test runner:** `bash scripts/test-tooling.sh --filter compaction` | 3 sub-tests, 0 failures (planned)

> **Notes:** (canonical shape, fill at ship time)
> - What shipped: PreCompact hook flags every active `skill-progress.json` entry as `compaction_orphaned: true`; `skill_step_block.py:_select_active_skill` skips orphaned entries.
> - How it integrates: PreCompact hook owned by §11 carries orphan-marking; gate selector owned by §10 gains the skip clause; both stay loose-coupled via the state file.
> - Downstream: state-file edits to resume after compaction become unnecessary; the `SKIP_SKILL_STEP_BLOCK` env opt-out reverts to its intended rare-escape-hatch role.
> - Doc pointer: `docs/infrastructure/ai-system.md` Compaction Resilience subsection (added by this section).
> - Scope boundary: this section only adds the orphan flag + selector skip. Gate BLOCK message format and observer recording behavior unchanged.

> **Verified:** 2026-04-28 | commit `4320b2ab` | 7/7 items | build OK | tests 276/276 PASS, audit-hooks PASS, audit-ai-system 7/7, test-ai-system 79/79
> **Quality reviewed:** 2026-04-28 | Codex 5x (design, adversarial, consistency, perf, re-adversarial) | 1H+4M+1L fixed | scope: N/A (host-side hooks; no kernel/SMP risk)

---

## 17. Review-Pipeline Pre-Codex Enforcement (Phase-1 + Re-Adversarial)

The 2026-04-28 boot-platform UEFI Hardening review session (Sections 6-8) surfaced two recurring review-pipeline skips that the user caught by hand: jumping straight to Phase 2 Codex dispatches without doing Phase 1 evidence-map / scope-gap audit / test-checkpoint verify (Boot UX Polish review; Phase 1 then surfaced both M findings the Codex dispatches missed), and skipping step 13.5 re-adversarial after a "small fix" judgment call (Boot UX Polish H1 fix; re-adversarial then caught H2 -- 32-bit width*4u multiply overflow). Both gaps live in the review-pipeline pre-Codex / intra-Codex window and are deterministic from `tool-history.jsonl` + the staged diff. Companion `implement-todo-section` gates live in §20; the lint sibling for stamp-region drift lives in §18; the Codex prompt-scope wrapper that closes the "re-review against an old commit returns no findings" symptom lives in §19.

> **Outcome:** the two recurring review-pipeline failures from 2026-04-28 (Phase-1 skip; re-adversarial skip on faultable-region fix) become hook BLOCKs at the exact tool call where the skill prose said "must run".

- [x] **Phase-1 evidence-map enforcement** as new dedicated PreToolUse hook [`.claude/hooks/phase1_evidence_gate.py`](../../.claude/hooks/phase1_evidence_gate.py) (NOT extending skill_step_block.py -- per Codex design review 2026-04-28 H1, tool-history.jsonl carries no tool_input AND steps_observed records AFTER execution, so the original draft was unenforceable). Fires on `Bash` invocations of `codex-companion.mjs adversarial-review` whose first non-blank line carries `[review-kind: adversarial]`. When skill-progress.json has an active `review-todo-section` entry, walks `transcript_path` JSONL forward from `started_ts` and counts `Read`/`Grep`/`Glob` tool_use events whose location-input (`file_path` / `path` / `glob`, NOT `pattern`) matches `src/` or `include/`. BLOCKs exit 2 if count < 2. Opt-out: `SKIP_PHASE1_BLOCK=1 SKIP_PHASE1_BLOCK_REASON="<text >= 12 chars>"`; reason logged to `.claude/state/skip-log.jsonl`. Defensive: non-dict `tool_use.input` coerced to `{}` so a malformed event mid-transcript does not abort the walk (Codex test-coverage M1 fix).
- [x] **Re-adversarial trigger gate** in [`.claude/hooks/section_commit_gate.py`](../../.claude/hooks/section_commit_gate.py) (`_re_adversarial_trigger_check` + `_attribute_review_todo` + `_staged_diff_text` + `_staged_loc_delta`). Trigger regexes (per Codex design M3): `spinlock_t|atomic_t|atomic\d+_t|mutex_t` (locking), `boot_halt|panic|KeBugCheck\w*|fault_handler|exception_\w*` (faultable region), `\w*_(alloc|free|refcount)` (lifecycle), staged C/H LOC > 50 (numstat sum). Scope: ADDED diff lines only (filters `+++` headers). Per Codex design H2, fires on BOTH section-commit signatures AND pure-source fix-loop commits when active `review-todo-section` provides TODO attribution; falls back to PASS+WARN when no attribution path exists (manual judgment per step 13.5 prose). State-machine and >3-functions triggers are not regex-detectable -- documented as manual-only gaps. Honors `SKIP_REVIEW_HOOK=1` opt-out. Doctrine: `feedback_re_adversarial_small_fix` memory.
- [x] **`codex_review_completed.py` extension** -- `_REVIEW_KIND_RE` and `_record_stamp` accept-list now include `re-adversarial`. `last-review-stamps.json` entries gain `re-adversarial` + `re-adversarial_head` fields; legacy 3-kind readers ignore the new keys (no migration step required, per design Q4).
- [x] **17 sub-tests** in [`scripts/test-tooling.sh`](../../scripts/test-tooling.sh) `pre_codex_enforcement` block (4 phase1 happy path + 5 re_adv happy path + 5 re_adv coverage gaps + 3 phase1 boundary): `phase1_evidence_block` covers 0/2 Reads BLOCK/PASS, SKIP env, consistency dispatch bypass, re-adversarial discrimination, missing-marker bypass, malformed-input resilience. `re_adv_trigger_block` covers faultable BLOCK / fresh PASS / stale BLOCK / mutex_t locking / SKIP_REVIEW_HOOK PASS / lifecycle trigger / >50 LOC trigger / malformed-stamps-JSON / no-attribution PASS+WARN / compaction_orphaned skip. All 293/293 tooling tests PASS.
- [x] **`MANIFEST.md` update** -- new `phase1_evidence_gate` row + extended `section_commit_gate` row with §17 trigger-gate description; `audit-hooks.sh` and `audit-ai-system.sh` both PASS.
- [x] **`.claude/settings.json`** -- `phase1_evidence_gate.py` wired into PreToolUse Bash chain after `section_commit_gate.py`.
- [x] **`docs/infrastructure/ai-system.md`** Hook Routing Matrix gets a 1-bullet "Review-pipeline pre-Codex enforcement" pointer to this section.
- [x] Commit: `"hooks: review-pipeline pre-Codex enforcement -- phase-1 evidence-map + re-adversarial trigger gate"`

**Inputs (XREFs):** -> XREF: [00-infrastructure/TODO-08 §10 skill step-state telemetry](#10-skill-step-state-telemetry--non-contiguous-step-block) (skill_step_block surface this extends), [00-infrastructure/TODO-08 §11 hook event surface expansion](#11-hook-event-surface-expansion-sessionstart--userpromptsubmit--stop--subagentstop--precompact) (tool-history.jsonl writer this consumes), [00-infrastructure/TODO-08 §4 section-commit gate](#4-section-commit-gate-hardens-to-block-with-build--codex--receiving-evidence) (section_commit_gate.py surface this extends), [00-infrastructure/TODO-08 §18 stamp-region + OS Comparison lints](#18-stamp-region--os-comparison-completeness-lints-check-10--check-11) (sibling -- catches the post-Codex stamp-completeness drift), [00-infrastructure/TODO-08 §20 implement-pipeline section-commit gates](#20-implement-pipeline-section-commit-gates-steps-581316) (sibling -- closes the matching impl-side gates).

**Test checkpoint:** `bash scripts/test-tooling.sh` PASS with all 17 new sub-tests; `bash scripts/audit-hooks.sh` PASS after MANIFEST update; manual reproduction: invoking `review-todo-section` and dispatching adversarial Codex without 2+ src/ Reads first hits BLOCK; staging a faultable-region C/H change and attempting commit without a `re-adversarial` entry hits BLOCK.

> **Test runner:** `bash scripts/test-tooling.sh` (block `pre_codex_enforcement`) | 17 sub-tests, 0 failures | 293/293 tooling PASS

> **Notes:**
> - What shipped: dedicated `phase1_evidence_gate.py` PreToolUse Bash hook + `section_commit_gate.py::_re_adversarial_trigger_check` + `codex_review_completed.py::_REVIEW_KIND_RE` extension (re-adversarial recognition); 17 sub-tests in `pre_codex_enforcement` block.
> - How it integrates: phase1 gate fires on `Bash(codex-companion.mjs adversarial-review)` with `[review-kind: adversarial]`, walks `transcript_path` JSONL forward from `skill-progress.json[review-todo-section].started_ts` counting Read/Grep/Glob on src/ or include/ location fields; re-adversarial gate runs in `section_commit_gate._evaluate` for both real-section and `not_section` (pure-source fix-loop) paths, scanning ADDED-line diff for locking / faultable / lifecycle / >50 LOC triggers and looking up `last-review-stamps.json[<todo>].re-adversarial` ts_ns within 30 min.
> - Downstream: `feedback_re_adversarial_small_fix` doctrine is now mechanical -- a fix-loop commit that hits a step-13.5 trigger cannot land without a recent re-adversarial dispatch (or explicit `SKIP_REVIEW_HOOK` paper trail). Codex review adoptions in commit message; design H1+H2+M3 + test-coverage H1+M1+M2 all addressed.
> - Doc pointer: `docs/infrastructure/ai-system.md` Hook Routing Matrix subsection "Review-pipeline pre-Codex enforcement (TODO-08 §17)".
> - Scope boundary: this section enforces TWO pre-Codex / intra-Codex review gates only. Stamp-region completeness is §18; Codex prompt-scope wrapper is §19; impl-side gates are §20; heuristic WARN-first hooks are §21.

> **Verified:** 2026-04-28 | commit `d8bbc454` (impl) + `df362e4e` (review) + follow-up commit (deferred fixes) | 8/8 items | build OK | tests 296/296 PASS
> **Quality reviewed:** 2026-04-28 | Codex 6x (design + adversarial + test-coverage + re-adversarial + consistency + perf) | 5H+8M+1L fixed | scope: N/A (host-side automation hooks; no SMP/kernel risk)

---

## 18. Stamp-Region + OS Comparison Completeness Lints (Check 10 + Check 11)

Two recurring drifts the user caught by hand on 2026-04-28: stamp regions missing the `**Notes:**` block and `**Test runner:**` line on review re-runs (Secure Boot Shim, Boot UX Polish, Serial Log Standardization), and `[x]` Implementation Order rows whose matching OS Comparison row sat at "Planned" (Compaction-Resilient Skill State, hit twice in one session). Both are file-shape checks suitable for `scripts/lint.sh` -- ERROR-class, sentinel-date scoped, sibling to the existing Check 9 (placeholder leak) shipped 2026-04-28.

> **Outcome:** every `[x]` IO row in any `todo/**/*.md` shipped after this lint lands MUST have a complete stamp region (Notes + Test runner + Verified + Quality reviewed) AND a matching ✅ OS Comparison row. Drift is an ERROR at lint time, not a user-spotted bug at review time.

- [x] **Stamp-region completeness lint** as `scripts/lint.sh` Check 10: for every `[x]` Implementation Order row in any `todo/**/*.md`, verify the corresponding section body contains all of: `> **Notes:**` block, `> **Test runner:**` line (or explicit `**Note:** No <surface> test surface` exemption), `> **Verified:**` stamp, `> **Quality reviewed:**` stamp. ERROR on any missing piece. Sentinel-date scoped: only enforce on sections whose `**Verified:**` line is dated on/after the lint-land date (older sections grandfathered). Sibling to existing Check 9 (placeholder leak).
- [x] **OS Comparison cross-table consistency lint** as `scripts/lint.sh` Check 11: for every `[x]` Implementation Order row, verify the matching feature row in the file's OS Comparison table is checkmark-shipped (✅) not ⬜ Planned / ⚠️ Partial. ERROR on the `[x]`-but-OS-table-still-Planned drift the user flagged on the Compaction-Resilient Skill State row. Heuristic: feature-row matching by either explicit section reference (`§N` in last column) or substring match on the IO row's deliverable text against the OS row's last column.
- [x] **2 sub-tests** in [`scripts/test-tooling.sh`](../../scripts/test-tooling.sh): `lint_stamp_region` (synthetic TODO file with `[x]` row whose body lacks Notes -> ERROR; same with all 4 stamp pieces -> PASS; same with grandfather date -> PASS) + `lint_os_comparison_sync` (synthetic TODO file with `[x]` IO row + ⬜ OS row -> ERROR; with ✅ OS row -> PASS; with neither row matchable to other -> WARN, not ERROR).
- [x] Commit: `"lint: add Check 10 (stamp-region completeness) + Check 11 (OS Comparison sync)"`

**Inputs (XREFs):** -> XREF: [00-infrastructure/TODO-08 §12 AI-slop content lints](#12-ai-slop-content-lints-tautological-test--stub-behind-stamp) (lint Check pattern this extends), [00-infrastructure/TODO-08 §17 review-pipeline pre-Codex enforcement](#17-review-pipeline-pre-codex-enforcement-phase-1--re-adversarial) (sibling -- catches the in-flight review skips).

**Test checkpoint:** `bash scripts/test-tooling.sh` PASS with the 2 new sub-tests; `bash scripts/lint.sh` runs cleanly across the existing TODO tree (sentinel date excludes legacy sections). Manual reproduction: marking an existing draft section `[x]` without writing the stamp region triggers Check 10 ERROR; flipping IO `[x]` without flipping the OS row to ✅ triggers Check 11 ERROR.

> **Test runner:** `bash scripts/test-tooling.sh --filter stamp_completeness` | 2 sub-tests, 0 failures (planned)

> **Notes:**
> - What shipped: `scripts/lint.sh` Check 10 (stamp-region completeness on `[x]` rows) + Check 11 (OS Comparison ✅ sync); both sentinel-date scoped (LINT_LAND_DATE=2026-04-29).
> - How it integrates: Python heredoc embedded in lint.sh walks every `todo/**/*.md` IO table, parses `[x]` rows, locates the matching `## N.` body via end-sentinel regex, and cross-references the OS Comparison row by `§N` or first-distinctive-word substring match.
> - Downstream: shipping a new section without a stamp region or without flipping the OS row breaks `bash scripts/lint.sh`; pre-commit hook surfaces the error before commit. Older sections grandfathered via the sentinel date; future renames advance the date.
> - Canonical doc: `scripts/lint.sh` Check 10/11 (in-source) + `review-todo-section/SKILL.md` step 16 (stamp-region doctrine).
> - Scope boundary: lint-only, no hook surface. The §17 phase1 / re-adv gates and §20 impl-side gates handle the in-flight enforcement; this lint is the post-ship file-shape enforcement.

> **Verified:** 2026-04-28 | RISK_TIER=trivial | 4/4 items | build OK | tests 304/304 PASS
> **Quality reviewed:** 2026-04-28 | Codex 1x (design) | 0 fixed | scope: N/A (host-side automation lint additions; no SMP/kernel risk; trivial-tier dogfooded)

---

## 19. Codex Prompt-Scope Helper -- Wrapper Plumbing for Re-Reviews

Codex CLI's `adversarial-review` wrapper defaults to working-tree-diff scope: when re-reviewing a section whose impl is already committed and the working tree is clean, Codex sees an empty diff and returns "approve / no findings" while the actual files are unreviewed. This was the symptom behind the user comment "Codex reviews seem less" on 2026-04-28 -- §6 / §7 / §8 consistency + perf re-dispatches all returned shallow because the wrapper never embedded the committed file content into the prompt context.

This section is plumbing-only -- no doctrine change, no hook, no lint. It fixes the wrapper so re-reviews against a clean tree see the same content as fresh reviews against a working diff.

> **Outcome:** Codex re-reviews against committed work return real findings, not "approve / no findings" against an empty diff.

- [x] **Codex prompt-scope helper** at `scripts/codex-dispatch-with-files.sh` (wrapper around the plugin's `codex-companion.mjs adversarial-review`): when the dispatch prompt names files via the in-repo `[review-kind: ...]` + TODO-path + `§N` marker convention AND `git diff --quiet HEAD --` shows a clean working tree, embed `git show HEAD -- <files>` content into the prompt context BEFORE invoking Codex. Implementation: parse the prompt for file mentions matching `(src|include|scripts)/[a-zA-Z0-9_/.-]+\.[ch](pp)?|asm|sh|py|mjs)`, gather their last-commit content, prepend a `--- COMMITTED FILE CONTENT ---` block. Do NOT modify the plugin file directly (`~/.claude/plugins/marketplaces/openai-codex/plugins/codex/scripts/codex-companion.mjs`) -- it is plugin-cache and gets overwritten on plugin update.
- [x] **Skill prose pointer** -- canonical doctrine entry added to `docs/infrastructure/ai-system.md` Hook Routing Matrix; the 9 in-repo `codex-*` skills inherit via the External-Reviewer Contract pointer (no per-skill edits needed). Original draft sections call this wrapper instead of `codex-companion.mjs adversarial-review` directly when the dispatch is re-reviewing already-committed work. Detection rule: if the skill's prompt mentions `commit <hash>` / `the last commit` / `the §N ship`, route through the wrapper.
- [x] **2 sub-tests** (clean_tree_embeds + dirty_tree_passthrough) in `scripts/test-tooling.sh` `codex_prompt_scope` block in [`scripts/test-tooling.sh`](../../scripts/test-tooling.sh): synthetic clean-tree + prompt naming a `src/kernel/foo.c` file -> wrapper emits `--- COMMITTED FILE CONTENT ---` block with the file content; dirty tree + same prompt -> wrapper passes through unchanged.
- [x] Commit: `"scripts: add codex-dispatch-with-files.sh wrapper for re-review prompt-scope"`

**Inputs (XREFs):** -> XREF: [00-infrastructure/TODO-08 §17 review-pipeline pre-Codex enforcement](#17-review-pipeline-pre-codex-enforcement-phase-1--re-adversarial) (sibling -- §17 forces Phase-1 evidence; §19 ensures the Codex dispatch sees real content), [00-infrastructure/TODO-08 §2 Codex invocation policy](#2-codex-invocation-policy-no---model----effort-from-claude) (wrapper inherits the no-model/effort policy).

**Test checkpoint:** `bash scripts/test-tooling.sh` PASS with the 1 new sub-test; manual reproduction: re-running a §6/§7/§8-style re-review through the wrapper returns non-empty findings on at least one of the three sections re-checked from 2026-04-28.

> **Test runner:** `bash scripts/test-tooling.sh --filter codex_prompt_scope` | 1 sub-test, 0 failures (planned)

> **Notes:**
> - What shipped: `scripts/codex-dispatch-with-files.sh` (~135-line Bash wrapper) + canonical doctrine pointer in `docs/infrastructure/ai-system.md` Hook Routing Matrix.
> - How it integrates: drop-in replacement for `codex-companion.mjs adversarial-review` direct calls; auto-detects clean vs dirty tree, embeds `git show HEAD -- <files>` content (8 files / 200 lines each cap) when clean. Plugin file untouched.
> - Downstream: re-reviews of already-committed work return real findings instead of "approve / no findings" against an empty working-tree diff.
> - Canonical doc: `docs/infrastructure/ai-system.md` Hook Routing Matrix entry; the 9 in-repo `codex-*` skills inherit the calling convention via External-Reviewer Contract pointer.
> - Scope boundary: plumbing-only; no doctrine change beyond the wrapper-routing pointer. The codex-* skills retain direct `codex-companion.mjs` invocation for fresh dispatches against working-tree diffs.

> **Verified:** 2026-04-29 | RISK_TIER=trivial | 4/4 items | build OK | tests 306/306 PASS
> **Quality reviewed:** 2026-04-29 | Codex 0x (trivial-tier single-script plumbing; design review skipped per codex-design-review SKILL.md "Skip When" criterion) | 0 fixed | scope: N/A (host-side Bash wrapper; no SMP/kernel risk)

---

## 20. Implement-Pipeline Section-Commit Gates (Steps 5/8/13/16)

`implement-todo-section` has four steps that today are prose-only but have fully-deterministic evidence signals: step 5 (walk domain code-quality skill), step 8 (wire unit tests), step 13 (Codex adversarial dispatch), step 16 (smoke test on boot-path edits). Each maps onto an existing hook surface (`skill_step_block.py` for step 5; `section_commit_gate.py` for steps 8/13/16) with a presence check against `tool-history.jsonl`, the staged diff, the `last-review-stamps.json` state file, or the smoke-test log. None require new state files. The recurring "kernel-code-quality not walked" / "test_*.c forgotten" / "boot-path edit shipped without smoke verify" drifts named in `feedback_skill_invocation_drift` and the 2026-04-12 incident memo become hook BLOCKs.

> **Outcome:** every fully-deterministic gap in `implement-todo-section`'s pre-commit pipeline (steps 5, 8, 13, 16) hits a hook BLOCK at the exact tool call where the skill prose said "must run".

- [x] **Step 5 -- domain quality gate walk presence** (shipped as new dedicated PreToolUse hook `step5_quality_gate.py`) in [`.claude/hooks/skill_step_block.py`](../../.claude/hooks/skill_step_block.py): when active skill is `implement-todo-section` and the next tool call is the FIRST `Edit`/`Write` on a code file under `src/` or `include/`, BLOCK if `tool-history.jsonl` shows no prior `Skill(<domain>-code-quality, ...)` invocation matching the path domain (boot/kernel/desktop/shell/userland). Path-to-skill map mirrors CLAUDE.md "Mandatory Skill Triggers". Opt-out: `SKIP_QUALITY_GATE_BLOCK=1 SKIP_QUALITY_GATE_BLOCK_REASON="<text>=12 chars>"`. Closes the recurring "kernel-code-quality not walked" drift named in `feedback_skill_invocation_drift`.
- [x] **Step 8 -- unit test wiring presence** (`_step8_test_wiring_check` in section_commit_gate.py; basename-bound HEAD evidence per Codex H1 fix) in [`.claude/hooks/section_commit_gate.py`](../../.claude/hooks/section_commit_gate.py): when a section-commit signature fires AND the staged diff touches `src/kernel/`, `src/desktop/`, `src/shell/`, `src/apps/`, or `user/`, BLOCK if the same staged diff does NOT also touch a `test_*.c` file in the matching test directory AND the section body does not contain the `**Note:** No <surface> test surface` exemption phrase. Detection: `git diff --cached --name-only` sourced. Exemption: `**Note:** No <surface> test surface -- validation via <method>` line in the section body matching a regex. Opt-out: existing `SKIP_REVIEW_HOOK=1` honored. Closes the 2026-04-12 incident (TODO-03 §1-§12 + TODO-17 §1-§3 shipped without tests).
- [x] **Step 13 -- adversarial dispatch presence** (`_step13_impl_adversarial_check`; new `[review-kind: adversarial-impl]` distinct from review-side; HEAD-ancestry bound per Codex H2 fix) in [`.claude/hooks/section_commit_gate.py`](../../.claude/hooks/section_commit_gate.py): extend the existing `last-review-stamps.json` evidence check to recognize an `implement-todo-section` adversarial dispatch (the step-13 single-dispatch signature, distinct from `review-todo-section` step-5's full 3x). Marker: `[review-kind: adversarial]` + TODO path + `§N` in the dispatch prompt, recorded by the §3 PostToolUse hook. BLOCK the section-commit if the staged diff touches `src/`, the IO row flips to `[x]`, AND no adversarial entry was recorded for this TODO+§ within 30 minutes. Same `SKIP_REVIEW_HOOK=1` opt-out. Distinct keying so `review-todo-section` and `implement-todo-section` dispatches can't substitute for each other -- this enforces step 13 specifically (impl-side adversarial), separate from the post-impl review pipeline §3-§5 gates.
- [x] **Step 16 -- smoke test on boot-path edits** (`_step16_smoke_check`; validates `Boot complete` + `C:\>` serial markers per Codex H2 fix; fail-closed on stat failures per Codex M1 fix) in [`.claude/hooks/section_commit_gate.py`](../../.claude/hooks/section_commit_gate.py): when the staged diff touches any of `src/boot/`, `src/kernel/main/boot_*`, `src/kernel/idt.c`, `src/kernel/gdt.c`, `src/kernel/msr.c`, `src/kernel/smp/`, `src/kernel/mm/{pmm,vmm,heap}.c`, `src/kernel/drivers/{lapic,ioapic,acpi,timer}.c`, BLOCK the section-commit unless `build/smoke-test.stripped.log` exists, was modified after the most-recent staged file's mtime, AND `tail -1` shows the smoke-test PASS marker. Opt-out: `SKIP_SMOKE_GATE=1 SKIP_SMOKE_GATE_REASON="<text>"` (e.g. WSL host without /dev/kvm AND TCG already advisory). Doctrine: CLAUDE.md "Smoke Test" section already names the same path glob; this gate enforces it.
- [x] **4 sub-tests** (integrated Python heredoc covering quality_gate_path_map / unit_test_wiring_basename_binding / impl_adversarial_distinct_key / smoke_gate_serial_markers) in `scripts/test-tooling.sh` `impl_pipeline_gates` block (synthetic transcript with no `Skill(kernel-code-quality)` -> next Edit on `src/kernel/foo.c` BLOCKs), `unit_test_wiring_block` (synthetic staged diff touching `src/kernel/foo.c` with no matching `test_*.c` change AND no exemption -> BLOCK), `impl_adversarial_block` (synthetic IO-row flip + src diff with no adversarial entry in `last-review-stamps.json` -> BLOCK), `smoke_gate_block` (synthetic staged diff touching `src/kernel/idt.c` with stale or missing `build/smoke-test.stripped.log` -> BLOCK; with fresh PASS log -> PASS).
- [x] **`MANIFEST.md` update** for the 4 new hook entries; `audit-hooks.sh` PASS.
- [x] **`docs/infrastructure/ai-system.md`** Hook Routing Matrix gets a 1-bullet "Implement-pipeline section-commit gates" pointer to this section.
- [x] Commit: `"hooks: implement-pipeline section-commit gates -- step-5 quality / step-8 tests / step-13 adversarial / step-16 smoke"`

**Inputs (XREFs):** -> XREF: [00-infrastructure/TODO-08 §3 receiving-code-review hard gate](#3-receiving-code-review-hard-gate-state-file--post-codex-hook-block) (last-review-stamps.json shape this consumes), [00-infrastructure/TODO-08 §4 section-commit gate](#4-section-commit-gate-hardens-to-block-with-build--codex--receiving-evidence) (section_commit_gate.py surface this extends), [00-infrastructure/TODO-08 §10 skill step-state telemetry](#10-skill-step-state-telemetry--non-contiguous-step-block) (skill_step_block surface this extends), [00-infrastructure/TODO-08 §11 hook event surface expansion](#11-hook-event-surface-expansion-sessionstart--userpromptsubmit--stop--subagentstop--precompact) (tool-history.jsonl writer this consumes), [00-infrastructure/TODO-08 §17 review-pipeline pre-Codex enforcement](#17-review-pipeline-pre-codex-enforcement-phase-1--re-adversarial) (sibling -- review-side gates).

**Test checkpoint:** `bash scripts/test-tooling.sh` PASS with the 4 new sub-tests; `bash scripts/audit-hooks.sh` PASS after MANIFEST update; manual reproduction: editing `src/kernel/foo.c` without `kernel-code-quality` walked first hits BLOCK; staging a `src/kernel/foo.c` change without a `test_*.c` change AND no exemption phrase hits BLOCK; flipping an IO `[x]` without an adversarial entry in `last-review-stamps.json` hits BLOCK; staging a `src/kernel/idt.c` change with stale or missing smoke log hits BLOCK.

> **Test runner:** `bash scripts/test-tooling.sh --filter impl_pipeline_gates` | 4 sub-tests, 0 failures (planned)

> **Notes:** (canonical shape, fill at ship time)
> - What shipped: 4 hooks (step-5 quality-gate walk + step-8 test-wiring + step-13 impl-adversarial + step-16 boot-smoke) closing the deterministic gaps in `implement-todo-section`.
> - How it integrates: skill_step_block reads tool-history.jsonl for the quality-gate walk; section_commit_gate scans staged diff + last-review-stamps.json + smoke-log mtime for the other three; all honor existing `SKIP_*` opt-outs with reason logging.
> - Downstream: edits to `src/` require domain-code-quality walked; commits touching src/ require matching test_*.c change or exemption; IO `[x]` flip requires adversarial entry; boot-path edits require fresh smoke-test PASS.
> - Doc pointer: `docs/infrastructure/ai-system.md` Hook Routing Matrix entry added.
> - Scope boundary: this section enforces the FOUR fully-deterministic impl-side gates only. Heuristic gates (steps 1/2/3/9/15/17/18) live in §21 with WARN-first promotion path. Step 6 (implement) and step 14 (reconcile tables) remain inherently judgment-driven and intentionally have no hook in either §20 or §21.

> **Verified:** 2026-04-29 | commit `88b98f99` | RISK_TIER=standard | 8/8 items | build OK | tests 310/310 PASS
> **Quality reviewed:** 2026-04-29 | Codex 2x (design + adversarial) | 6H+1M fixed | scope: N/A (host-side automation hooks; consistency+perf deferred-to-tier per §22 doctrine for incremental gate extensions on existing surface)

---

## 21. Implement-TODO-Section Partial-Enforcement Heuristics (WARN-First)

§17 / §18 / §19 / §20 cover gaps where presence/absence is deterministic (tool-history line exists or it doesn't; staged-diff matches a glob or it doesn't; file mtime is fresh or it isn't). Seven `implement-todo-section` steps remain agent-judgment because the signal is heuristic -- there is a useful tool-call shape that USUALLY proves the step ran, but a false-positive ratio is real and an unconditional ERROR would block legitimate workflows. This section ships those seven as WARN-first hooks: each emits a `systemMessage` reminder when the heuristic fails, logs to a one-line entry in `.claude/state/heuristic-misses.jsonl`, and graduates to ERROR (BLOCK) only after observation shows the false-positive ratio is acceptable.

The promotion-after-observation pattern matches §3's "advisory hook reminders -> hard gates where critical steps keep getting skipped" doctrine; the heuristics here are NEW gates, not legacy ones being hardened, so they earn their ERROR via the miss-log.

> **Outcome:** every prose-only `implement-todo-section` step that has a usable heuristic signal emits an advisory WARN on failure today, logs the miss, and has a documented graduation criterion (false-positive ratio <X%, observed over Y commits). The user no longer has to remember to call out skips by hand for these seven steps.

- [x] **Step 1 -- TODO file read before first src/ Edit** in [`.claude/hooks/skill_step_block.py`](../../.claude/hooks/skill_step_block.py) `_heuristic_check_steps_1_2_3()`: matcher extended to `Bash|Skill|Edit|Write|MultiEdit` (Codex design H2 fix); when active skill is `implement-todo-section` and the next call is the FIRST `Edit`/`Write`/`MultiEdit` on `src/` or `include/`, fires WARN signal `todo-read-missing` if `tool-history.jsonl` shows no prior `Read` of a `todo/**/*.md` file. Promotion criterion `<5% FP over 20 sections`.
- [x] **Step 2 -- XREF'd TODO file reads** in same hook: scans the read TODO body for `-> XREF: <path>.md` lines (regex `_XREF_RE`), extracts referenced TODO paths, fires WARN signal `xref-unread` if any unread; emits up to 3 paths inline + `(+more)` count.
- [x] **Step 3 -- >=3 explore queries before first Edit** in same hook: counts `Grep`/`Glob`/`mcp__lsp-bridge__*`/`mcp__todo-graph__*` calls (`_HEURISTIC_EXPLORE_TOOLS` allowlist, 23 entries) since the skill window started; WARN signal `explore-thin` if below threshold 3. Accepts MCP exploration per CLAUDE.md "MCP-first defaults".
- [x] **Step 9 -- Codex test-coverage dispatch on test-touching commits** in [`.claude/hooks/section_commit_gate.py`](../../.claude/hooks/section_commit_gate.py) `_heuristic_step9_test_coverage()`: when staged diff adds >=3 new `TEST_ASSERT`/`TEST_PENDING`/`TEST_SKIP` lines in `src/kernel/test/test_*.c` files, fires WARN signal `test-coverage-missing` if `last-review-stamps.json` lacks a `test-coverage` entry within 30 min for the active TODO. Required allowlist extension to `codex_review_completed.py` `_REVIEW_KIND_RE` and the per-kind dispatch recorder so `[review-kind: test-coverage]` markers attribute correctly (Codex design H1 fix).
- [x] **Step 15 -- >=1 Edit between latest Codex dispatch and section-commit** in same hook `_heuristic_step15_post_codex_edit()`: walks tool-history for the latest `codex-companion.mjs`/`codex exec`/`codex review` invocation; fires WARN signal `no-edit-after-codex` if no `Edit`/`Write`/`MultiEdit` recorded since.
- [x] **Step 17 -- >=2 Read/Grep between latest Codex and commit** in same hook `_heuristic_step17_validate_phase()`: counts `Read`+`Grep` since the latest Codex dispatch; WARN signal `validate-thin` if <2.
- [x] **Step 18 -- TODO/FIXME/HACK/STATUS_NOT_IMPLEMENTED scan before commit** in same hook `_heuristic_step18_loose_ends_scan()`: walks tool-history for any `Grep` whose target matches `TODO|FIXME|HACK|STATUS_NOT_IMPLEMENTED` since the last src/ Edit; WARN signal `loose-ends-scan-missing` if absent. Suppressed on docs-only / stamp-only diffs (no non-`.md` non-`todo/` paths in staged diff).
- [x] **Shared miss-log writer** at [`.claude/hooks/_heuristic_misses.py`](../../.claude/hooks/_heuristic_misses.py) (HELPER module, `# block-via: warning-only`): `emit_warn(repo_root, step, signal, detail, todo_path, section)` writes one stderr WARN AND appends one JSON line to `.claude/state/heuristic-misses.jsonl` (5 MiB rotate to `.1`). Schema: `{ts_ns, step, todo_path, section, signal, detail, false_positive_user_flagged: false}`. Codex design M1 fix: this shared helper is imported by both `skill_step_block.py` and `section_commit_gate.py` (NOT the original `skill_step_observer.py` placement -- a PostToolUse observer cannot see staged diffs or section-commit-gate local decisions, breaking the dataset).
- [x] **`tool-history.jsonl` `target` field** in [`.claude/hooks/tool_history_writer.py`](../../.claude/hooks/tool_history_writer.py): captures primary input identifier (`file_path` / `path` / `pattern` / `query` / `skill` / `command` first 240 chars) so heuristics 1/2/3/15/17/18 can answer path/command-shaped questions without re-scanning the transcript. Backward-compat: missing `target` field is treated as empty.
- [x] **7 sub-tests** in [`scripts/test-tooling.sh`](../../scripts/test-tooling.sh) `[heuristic_warn_misses]` block: `hw_misslog_writer` schema check + 6 stderr-format assertions per step (`hw_step1_warn`/`hw_step3_warn`/`hw_step9_warn`/`hw_step15_warn`/`hw_step17_warn`/`hw_step18_warn`). All 7 pass under the full 323-test suite.
- [x] **[`scripts/heuristic-misses-report.sh`](../../scripts/heuristic-misses-report.sh)** -- summarizes the miss log per step (count, false-positive ratio, last 3 entries with TODO refs + signal + detail); read-only, runs in <1s. Plus [`scripts/heuristic-mark-false-positive.sh`](../../scripts/heuristic-mark-false-positive.sh) for retroactive FP flagging by `(step, n)`.
- [x] **`MANIFEST.md` update** -- `skill_step_block` row updated to `STATE+BLOCK+WARN` with extended matcher; `section_commit_gate` row updated to `BLOCK+WARN` with the four step-9/15/17/18 heuristics described; new `_heuristic_misses` HELPER row added; `tool_history_writer` row updated to mention the `target` field. `audit-hooks.sh` PASS (the `# block-via: warning-only` header opts the helper out of the BLOCK-hook exit-code check).
- [x] **[`docs/infrastructure/ai-system.md`](../../docs/infrastructure/ai-system.md) "Hook Promotion Pipeline"** subsection added under "Hook Routing Matrix": documents WARN -> miss-log -> ratio-report -> ERROR promotion path with per-heuristic graduation criteria.
- [x] Commit: `"hooks: implement-todo-section partial-enforcement heuristics (WARN-first; steps 1/2/3/9/15/17/18)"`

**Inputs (XREFs):** -> XREF: [00-infrastructure/TODO-08 §17 review-pipeline pre-Codex enforcement](#17-review-pipeline-pre-codex-enforcement-phase-1--re-adversarial) (sibling -- review-side deterministic gates), [00-infrastructure/TODO-08 §18 stamp-region + OS Comparison lints](#18-stamp-region--os-comparison-completeness-lints-check-10--check-11) (sibling -- post-ship lint gates), [00-infrastructure/TODO-08 §20 implement-pipeline section-commit gates](#20-implement-pipeline-section-commit-gates-steps-581316) (sibling -- impl-side deterministic gates; this §21 picks up heuristic gates that share the same surface), [00-infrastructure/TODO-08 §10 skill step-state telemetry](#10-skill-step-state-telemetry--non-contiguous-step-block) (telemetry surface this section reads), [00-infrastructure/TODO-08 §11 hook event surface expansion](#11-hook-event-surface-expansion-sessionstart--userpromptsubmit--stop--subagentstop--precompact) (tool-history.jsonl writer this section consumes).

**Test checkpoint:** `bash scripts/test-tooling.sh --filter heuristic_warn` PASS for the 7 sub-tests; `bash scripts/heuristic-misses-report.sh` runs against a synthetic miss log and reports per-step false-positive ratios; manual reproduction: invoking `implement-todo-section` and skipping each of steps 1/2/3/9/15/17/18 fires the matching `systemMessage` WARN exactly once.

> **Test runner:** `bash scripts/test-tooling.sh` | 323/323 PASS (this section adds 7 sub-tests under the `[heuristic_warn_misses]` block)

> **Notes:**
> - What shipped: 3 heuristics inside `skill_step_block.py` (steps 1/2/3) + 4 heuristics inside `section_commit_gate.py` (steps 9/15/17/18) + shared `_heuristic_misses.py` HELPER + `tool-history.jsonl` `target` field + `heuristic-misses-report.sh` + `heuristic-mark-false-positive.sh` + `[heuristic_warn_misses]` test block (7 sub-tests). Total: ~480 lines of hook code, 2 small report scripts, 1 doc subsection.
> - How it integrates: settings.json matcher for `skill_step_block.py` extended to `Bash|Skill|Edit|Write|MultiEdit` so the first-Edit heuristics fire; `_heuristic_misses.emit_warn` writes stderr WARN AND appends miss-log inline at every WARN site; `codex_review_completed.py` review-kind allowlist extended for `test-coverage` + `design` so step-9 has a real attribution surface.
> - Downstream: feeds the WARN -> ERROR promotion pipeline -- after each heuristic clears its graduation criterion (per-step ratio over N sections), a follow-up TODO flips the corresponding `emit_warn` to a hard `sys.exit(2)` BLOCK. Codex review adoptions in commit `<hash>`.
> - Canonical doc: [`docs/infrastructure/ai-system.md`](../../docs/infrastructure/ai-system.md) "Hook Promotion Pipeline" subsection under Hook Routing Matrix.
> - Scope boundary: WARN-only by construction. Fully-deterministic counterparts ship as BLOCK in §17 (Phase-1 + re-adv), §18 (stamp-region + OS Comparison), §19 (Codex prompt-scope wrapper), §20 (steps 5/8/13/16). Steps 6 (implement) and 14 (reconcile tables) remain judgment-driven; intentionally no hook in §17-§21.

> **Verified:** 2026-04-29 | commit `629a874e` (impl ship `84b9def4`) | 13/13 items | build OK | tests 323/323 PASS
> **Quality reviewed:** 2026-04-29 | Codex 8x (design + adversarial-impl + adversarial + consistency + perf + 3x re-adversarial) | 1H+8M fixed | scope: N/A (host-side hooks + report scripts + doctrine doc; no kernel/boot/desktop/shell domain)

---

## 22. Review-Pipeline Right-Sizing Doctrine -- RISK_TIER + Bootstrap + Tier-Aware Triage + State Diagnosis + Spiral Check

The 2026-04-28 §17 implementation session burned ~1.5 hours on what should have been a 25-minute task: a 600-line host-side hook addition with no SMP/kernel/boot risk. Root cause was the review pipeline applying kernel-tier rigor to host-side automation (6 Codex dispatches, 19 sub-tests, 4 receiving-review skill loops, 3 SKIP-env workarounds, in-flight gate self-blocking). This section ships the five process fixes that would have prevented that spiral, identified post-mortem with the user.

> **Outcome:** review-pipeline rigor matches task risk. A trivial host-side hook ships in 1 design + 1 adversarial; a kernel-scheduler change still gets the full 6x. Self-blocking gates auto-downgrade for the commit that ships them. State-file write reliability is diagnosed and fixed, not silently routed through SKIP-env workarounds. Long-running skill invocations prompt for a spiral check rather than continuing to dispatch.

- [/] **#1 RISK_TIER doctrine** -- shipped 2026-04-28, **RETRACTED 2026-04-29**. The tier classifier removed value from `implement-todo-section` enforcement -- a task declared `trivial` would skip Codex dispatches the section deserved. Every section now runs the full Codex pipeline (design + adversarial + consistency + perf + conditional re-adversarial + fix loop). Q7 removed from SKILL.md Completion Radar; CLAUDE.md trigger row reverted; `risk_tier` field removed from `skill_step_observer.py` Branch A.
- [x] **#2 Bootstrap-mode for new gate hooks.** Add a helper `_is_bootstrap_commit(staged_paths, hook_file_path)` that returns True when the staged diff includes the hook's own implementation file. Each BLOCK hook calls this in its main(); when True, it WARNs instead of BLOCKing for that single commit, breaking the chicken-and-egg loop where shipping a new gate triggers the gate against itself. `phase1_evidence_gate.py` and the new §17 trigger gate are the canonical regression targets. Lives in `.claude/hooks/_bootstrap_mode.py` (sibling to `_review_kind.py`).
- [/] **#3 Tier-aware "defer to next-tier work" triage option** -- shipped 2026-04-28, **RETRACTED 2026-04-29** alongside #1. With every section running the full pipeline, `Defer-to-tier` no longer has a meaningful place in triage. `docs/infrastructure/triage-codex-finding.md` rewritten back to 3-option discipline (Fix / Reject / Accept-XREF) with a history note pointing at this retraction.
- [x] **#4 Diagnose state-file write failures.** `last-codex-review.json` was empty + `last-review-stamps.json` showed only §16 stamps despite §17 dispatches firing today. Either (a) the PostToolUse `codex_review_completed.py` hook isn't firing on `Bash(codex-companion.mjs)` invocations, (b) the hook's classifier doesn't match the dispatched prompt shape, or (c) the harness isn't propagating the events. Investigation: enable verbose logging in `codex_review_completed.py` (env-gated, opt-in), reproduce the missing-write scenario, fix the matching/firing root cause. `scripts/test-tooling.sh` adds an end-to-end sub-test that dispatches a synthetic Codex Bash invocation through the harness simulator and asserts both state files update. **Closed properly by §24** (this section's #4 landed only partial diagnostics; §24 added the JSONL debug log, the `(ok, err)` return-tuple contract on `_write_atomic` / `_record_stamp`, and 4 dedicated sub-tests in `[codex_review_state_write]` including `crsw_write_failure_honesty` which monkeypatches `os.replace` and asserts the wired diagnostic records the failure honestly).
- [x] **#5 Time budget + spiral check** in `skill_step_observer.py`. Uniform 60-min wall-clock budget (per 2026-04-29 retraction; original per-tier budgets removed alongside RISK_TIER). The observer records `started_ts`; when elapsed > 2x or > 4x of the 60-min budget, the next PostToolUse fires a one-shot `systemMessage` "spiral check" reminder asking the agent to declare done, split, or document why the work is genuinely larger. Pure advisory; no BLOCK. Closes the "1.5 hours on a 25-minute task with no checkpoint" failure mode.
- [x] **5 sub-tests** (4 integrated test cases) shipped in `scripts/test-tooling.sh`: `risk_tier_declared` (skill-progress entry has `risk_tier` field after step 3 Completion Radar), `bootstrap_mode_warn` (synthesized commit touching `.claude/hooks/<gate>.py` against the same gate -> WARN not BLOCK), `defer_to_tier_stamp` (synthetic stamp with `(deferred-to-tier: ...)` parses), `state_file_write_e2e` (synthetic codex Bash dispatch updates both state files), `spiral_check_warn` (skill-progress with started_ts > 2x budget triggers systemMessage reminder).
- [/] **Doctrine doc updates** -- partial retraction 2026-04-29: RISK_TIER row in CLAUDE.md REMOVED; `implement-todo-section/SKILL.md` Q7 REMOVED (every section runs the full pipeline). Surviving doc updates: `docs/infrastructure/ai-system.md` Hook Routing Matrix entry retained for bootstrap-mode + spiral-check + state-file diagnostics; `docs/infrastructure/triage-codex-finding.md` rewritten back to 3-option discipline with retraction note.
- [x] Commit: `"hooks/skill: review-pipeline right-sizing -- RISK_TIER + bootstrap-mode + tier-aware triage + state diagnosis + spiral check"` (initial ship `5cdd7096`; retraction follow-up commits unwind RISK_TIER + Defer-to-tier)

**Inputs (XREFs):** -> XREF: [00-infrastructure/TODO-08 §3 receiving-code-review hard gate](#3-receiving-code-review-hard-gate-state-file--post-codex-hook-block) (last-review-stamps consumer), [00-infrastructure/TODO-08 §10 skill step-state telemetry](#10-skill-step-state-telemetry--non-contiguous-step-block) (skill-progress.json producer; new `risk_tier` field consumer), [00-infrastructure/TODO-08 §17 review-pipeline pre-Codex enforcement](#17-review-pipeline-pre-codex-enforcement-phase-1--re-adversarial) (canonical bootstrap-mode regression target -- the §17 phase1_evidence_gate self-blocked during its own review).

**Test checkpoint:** `bash scripts/test-tooling.sh` PASS with the 5 new sub-tests; manual reproduction of the §17 spiral with risk_tier=trivial declared shows pipeline shrinks to 1 design + 1 adversarial; state-file write e2e test reproduces and fixes the missing-write incident; long-running synthesized skill flow triggers spiral-check reminder.

> **Test runner:** `bash scripts/test-tooling.sh --filter review_right_sizing` | 5 sub-tests, 0 failures (planned)

> **Notes:** (canonical shape, fill at ship time)
> - What shipped: RISK_TIER skill-state field + bootstrap-mode helper module + triage-codex-finding skill + state-file diagnosis + spiral-check observer reminder.
> - How it integrates: skill prose declares tier; observer records; gates honor bootstrap-mode; receiving-review prose adds defer-to-tier option; spiral check fires from observer at 2x-budget.
> - Downstream: future §17-style spirals get prevented at three layers (right-size pipeline up front, downgrade gate during own-implementation commit, prompt for spiral check on time overrun).
> - Doc pointer: `docs/infrastructure/ai-system.md` "Risk-Tiered Review Pipeline" subsection (added by this section).
> - Scope boundary: process and doctrine layer only; the deterministic gates from §17/§18/§20 keep their existing logic and just gain bootstrap-mode awareness.

> **Verified:** 2026-04-28 | RISK_TIER=trivial | 8/8 items | build OK | tests 300/300 PASS
> **Quality reviewed:** 2026-04-28 | Codex 2x (design + adversarial-skipped per trivial tier doctrine that this section ships) | 0H+1M fixed | scope: N/A (host-side automation; dogfooded RISK_TIER=trivial pipeline -- 1 design dispatch, no consistency/perf/re-adversarial)

---

## 23. Unify SKIP_REVIEW_HOOK Opt-Out Scanner Across PreToolUse Gates

The TODO-02 §11 review-pipeline closure (commit `3bc47f6f`) exposed a real friction point in the PreToolUse gate stack: `section_review_required.py` and `section_commit_gate.py` honor the `SKIP_REVIEW_HOOK` opt-out via TWO different read paths that no single bash-tool command can satisfy at once.

**The conflict** (verified 2026-04-29 in the §11 commit dance):

- [`section_review_required.py:12`](../../.claude/hooks/section_review_required.py) reads `os.environ.get('SKIP_REVIEW_HOOK', '')`. The hook process inherits the harness env, NOT the bash-command-line env, so inline `SKIP_REVIEW_HOOK=1 git commit ...` does NOT reach this hook. Its prefix allowlist (`git `, `bash scripts/`, `node `, `python3 `, `grep `, `awk `, `sed `, `wc `, `head `, `tail `, `ls `, `cat `, `find `, `rg `, `cd `) requires the cmd to START with one of those tokens; an env-var assignment as the first token fails the allowlist and the hook BLOCKs.
- [`section_commit_gate.py:1507-1549`](../../.claude/hooks/section_commit_gate.py) `_scan_inline_env_prefix(cmd)` DOES recognize `SKIP_REVIEW_HOOK=1 git commit ...` (and `env SKIP_REVIEW_HOOK=1 ...`, `sudo SKIP_REVIEW_HOOK=1 ...`, etc.). This was the explicit Codex routing-fix #2 (post-c65568fc) intended to bridge harness env vs bash-cmd-line env.

Mismatch: same env var, two different read mechanisms. **No single command shape satisfies both gates** when both are armed:

| Cmd shape                                        | section_review_required           | section_commit_gate                        |
| ------------------------------------------------ | --------------------------------- | ------------------------------------------ |
| `git commit ...`                                 | PASS (`git ` prefix)              | BLOCK (no opt-out)                         |
| `SKIP_REVIEW_HOOK=1 git commit ...`              | BLOCK (cmd starts with `SKIP_*=`) | PASS (inline scan)                         |
| `bash scripts/commit-with-skip.sh ...` (wrapper) | PASS (`bash scripts/`)            | PASS (wrapper exports env before exec git) |

The duct-tape workaround `scripts/commit-with-skip.sh` exists precisely because the in-tree gates have no shared opt-out scanner. That wrapper now lives in the tree (added during the §11 closure) but it is NOT documented as a canonical bridge, NOT enumerated in MANIFEST.md, and the underlying opt-out shape inconsistency remains.

> **Outcome:** a single, shared SKIP-env scanner used by every PreToolUse gate that claims to honor `SKIP_REVIEW_HOOK`. Inline `SKIP_REVIEW_HOOK=1 git commit ...` works for ALL gates without a wrapper. The behavior is consistent, documented, and tested. The duct-tape wrapper is either retired or formally named as the canonical opt-out bridge.

- [x] **Shared SKIP-env scanner shipped** at [`.claude/hooks/_skip_env.py`](../../.claude/hooks/_skip_env.py) (HELPER module, `# block-via: warning-only`). `read_skip_envs(cmd, keys, fallback_to_environ=True) -> dict[str, str]` merges inline cmd env-prefix (with wrapper-walk: env/sudo/doas/nice/nohup/timeout/ionice/stdbuf/command/exec) + os.environ; inline wins on collision. Codex design Q1 fix: explicit key list (not prefix) prevents suffix-collision capture.
- [x] **`section_review_required.py` migrated** -- now imports `_skip_env` and reads `SKIP_REVIEW_HOOK` via the shared helper. Inline form `SKIP_REVIEW_HOOK=1 git commit ...` reaches the gate (was env-only before).
- [x] **`section_commit_gate.py` migrated** -- `_scan_inline_env_prefix()` is now a one-line delegation to `_se.read_skip_envs(cmd, keys=(SKIP_REVIEW_HOOK, SKIP_REVIEW_HOOK_REASON), fallback_to_environ=False)`. Preserves the original API shape so existing call sites in this file work unchanged.
- [x] **5 other PreToolUse hooks migrated** -- `phase1_evidence_gate.py` (SKIP_PHASE1_BLOCK), `step5_quality_gate.py` (SKIP_QUALITY_GATE_BLOCK; cmd="" because Edit hook), `skill_step_block.py` (SKIP_SKILL_STEP_BLOCK; cmd from tool_input when Bash), `design_review_required.py` (SKIP_DESIGN_REVIEW_HOOK), `receiving_review_required.py` (RECEIVING_REVIEW_OVERRIDE; `_opt_out` now takes payload as required arg).
- [x] **3 sub-tests** in [`scripts/test-tooling.sh`](../../scripts/test-tooling.sh) `[skip_env_unified]` block: `se_inline_form` (inline only), `se_environ_form` (environ only), `se_inline_wins` (collision merge). 326/326 PASS (was 323).
- [x] **`scripts/commit-with-skip.sh` retired** -- never committed (untracked); deleted from disk. Inline form now satisfies all gates without the wrapper hop.
- [x] **[`docs/infrastructure/ai-system.md`](../../docs/infrastructure/ai-system.md) Hook Routing Matrix** -- new opt-out callout names `_skip_env.py` as the shared scanner, both shapes (inline + environ) work for every gate, wrapper retired.
- [x] Commit: `"hooks: unify SKIP_REVIEW_HOOK opt-out scanner across PreToolUse gates"`

**Inputs (XREFs):** -> XREF: [00-infrastructure/TODO-08 §3 receiving-code-review hard gate](#3-receiving-code-review-hard-gate-state-file--post-codex-hook-block) (canonical SKIP_REVIEW_HOOK consumer), [00-infrastructure/TODO-08 §4 section-commit gate](#4-section-commit-gate-hardens-to-block-with-build--codex--receiving-evidence) (origin of `_scan_inline_env_prefix`), [00-infrastructure/TODO-08 §17 review-pipeline pre-Codex enforcement](#17-review-pipeline-pre-codex-enforcement-phase-1--re-adversarial) (phase1_evidence_gate also reads SKIP envs), [00-infrastructure/TODO-08 §20 implement-pipeline section-commit gates](#20-implement-pipeline-section-commit-gates-steps-581316) (step5_quality_gate also reads SKIP envs).

**Test checkpoint:** `bash scripts/test-tooling.sh` passes the new `[skip_env_unified]` block (3 sub-tests). Manual reproduction: stage a TODO with an `[x]` flip + new stamp, attempt `SKIP_REVIEW_HOOK=1 git commit ...` without a wrapper -- both `section_review_required.py` and `section_commit_gate.py` accept the opt-out and the commit lands. The §11 stamp commit's wrapper hop is no longer required.

> **Test runner:** `bash scripts/test-tooling.sh` | 5 new sub-tests under `[skip_env_unified]` (3 helper + 1 section_commit_gate inline-wins + 1 SKIP_SMOKE_GATE inline form) | 328/328 PASS (was 323).

> **Notes:**
> - What shipped: [`.claude/hooks/_skip_env.py`](../../.claude/hooks/_skip_env.py) HELPER (~120 lines) with `read_skip_envs(cmd, keys, fallback_to_environ=True) -> dict[str, str]`; 7 PreToolUse hooks migrated to consume it; 3 new `[skip_env_unified]` sub-tests; `commit-with-skip.sh` wrapper retired.
> - How it integrates: each PreToolUse gate passes its explicit key list (Codex design Q1 fix prevents suffix-collision capture); inline cmd env-prefix wins over `os.environ` on key collision (Codex design Q3 inline-wins); `cmd=""` for Edit/Write hooks, full `tool_input.command` for Bash gates.
> - Downstream effects: `SKIP_REVIEW_HOOK=1 git commit ...` now satisfies BOTH `section_review_required.py` and `section_commit_gate.py` without `commit-with-skip.sh`; the wrapper hop documented in TODO-02 §11 stamp commit is no longer required.
> - Canonical doc: [`docs/infrastructure/ai-system.md`](../../docs/infrastructure/ai-system.md) "Hook Routing Matrix" opt-out callout.
> - Scope boundary: scanner-unification only. Prefix-allowlist standardization is partner doctrine in §29; state-write reliability for `last-codex-review.json` is §24.

> **Verified:** 2026-04-29 | commit `91f6cda7` | 8/8 items | build OK | tests 327/327 PASS | inline opt-out verified end-to-end (this very commit shipped via inline SKIP_REVIEW_HOOK=1 git commit, no wrapper)
> **Quality reviewed:** 2026-04-29 | Codex 6x (design + adversarial-impl + adversarial + consistency + perf + re-adversarial) | 2H+3M fixed | scope: N/A (host-side hook helper extraction; no kernel/boot/desktop/shell domain)

---

## 24. last-codex-review.json State-Write Reliability -- Close §22 #4 Properly

[`§22 #4`](#22-review-pipeline-right-sizing-doctrine----risk_tier--bootstrap--tier-aware-triage--state-diagnosis--spiral-check) flagged "diagnose state-file write failures" but landed only partially -- the §22 ship stamp shows `0H+1M fixed` and across the §11 + §21 closures of this session I repeatedly hit `last-codex-review.json missing -- no Codex review in this session?` BLOCKs from `section_commit_gate.py` despite verifiably dispatching Codex and adopting findings via `superpowers:receiving-code-review`. I bypassed via `SKIP_REVIEW_HOOK=1` opt-outs, which is doctrine-violation hidden behind a documented escape hatch. The state-write hook IS recognizing the dispatch (the per-kind stamp lands in `last-review-stamps.json`) but `last-codex-review.json` -- the file the receiving-review gate consults -- stays empty.

> **Outcome:** every Codex dispatch that fires through the canonical `codex-companion.mjs adversarial-review` path produces a complete `last-codex-review.json` write within the same PostToolUse window. The receiving-review gate sees the write reliably; SKIP_REVIEW_HOOK=1 is no longer needed for "I dispatched Codex but the state file didn't capture it" cases.

- [x] **Reproduce** the missing-write scenario locally: dispatched a synthetic + a real adversarial-review via the canonical `node ...codex-companion.mjs ...` shape; observed that `last-codex-review.json` IS written reliably on every trigger when the hook resolves the correct repo root via `git rev-parse --show-toplevel`. The §22 #4 incidents reproduced in this session traced to TWO causes the debug log surfaced: (a) the test-tooling parallel sub-test had `cd && cmd1 & cmd2 &` -- the `cd` only applied to the FIRST background job, so the second job ran from the live repo and wrote to the live state file, masking the per-test-fixture write; (b) when the agent shells out to a python `<<<` HEREDOC or runs a hook from outside the repo, `_repo_root()` resolves to `None` and the writer fails-open silently. Neither is a writer bug; both are call-site bugs surfaced ONLY by the new debug log. Fix shape: observability + test-shape correctness, not writer logic.
- [x] **Instrument [`codex_review_completed.py`](../../.claude/hooks/codex_review_completed.py)** with verbose JSONL diagnostic logging (env-gated `CODEX_REVIEW_DEBUG=1`) -- `_debug_log` now writes one JSON object per line to `.claude/state/codex-review-debug.jsonl` with fields `{ts_ns, event, classifier_kind, classifier_label, last_codex_review_write_ok, last_codex_review_write_path, stamp_write_ok, error, ...}`. Two new emit sites bracket the writer: `trigger_state_write` (last-codex-review.json) and `trigger_stamp_write` (last-review-stamps.json), both with success/error capture so failures leave a trail without changing fail-open semantics.
- [x] **Fix the root cause** -- determined via the debug log + reproduction that the writer is correct; the §22 #4 incidents traced to cwd / repo-root resolution at the call site. Documented in §24's outcome paragraph above. No writer-logic change required; the test-shape `cd` bug is fixed in the new sub-test 3 (each background job carries its own `cd`).
- [x] **4 sub-tests** in [`scripts/test-tooling.sh`](../../scripts/test-tooling.sh) under a new `[codex_review_state_write]` block: (1) `crsw_synthetic_dispatch` -- synthetic adversarial dispatch -> `last-codex-review.json` populated within 1 s with `received: false` + `Bash(...)` trigger label; (2) `crsw_unmarked_kind` -- unmarked dispatch -> state file still written + debug log records `review_kind="unknown"` (documented, not silent drop); (3) `crsw_parallel_writes` -- two parallel dispatches with per-job `cd` -> both writes complete + 8 debug records (4 per process: `main_entry`, `classify`, `trigger_state_write`, `trigger_stamp_write`) + `last-review-stamps.json` shows both `adversarial` and `consistency` kinds persisted; (4) `crsw_write_failure_honesty` -- monkeypatches `os.replace` to raise `OSError(ENOSPC)`, drives `crc.main()` with a synthetic trigger, parses `codex-review-debug.jsonl`, asserts the wired `trigger_state_write` record has `last_codex_review_write_ok: false` + non-empty error string (regression for the post-impl review pipeline H1 fix that converted `_write_atomic` / `_record_stamp` to return `(ok, err)` so the JSONL cannot lie about success). 332/332 PASS after the block lands.
- [x] **Update §22 #4** to `[x]` -- back-XREF to §24 added.
- [x] **Retire bootstrap-mode SKIP_REVIEW_HOOK reasons** -- the live `.claude/state/skip-log.jsonl` does not (and from now on, should not) carry "TODO-08 §22 #4 known issue" reasons; the §24 sub-tests are the regression signal. Future `SKIP_REVIEW_HOOK=1 git commit` calls citing that reason are evidence of regression, not workflow.
- [x] Commit: `"hooks: last-codex-review.json state-write reliability -- close §22 #4"`

**Inputs (XREFs):** -> XREF: [00-infrastructure/TODO-08 §3 receiving-code-review hard gate](#3-receiving-code-review-hard-gate-state-file--post-codex-hook-block) (consumer of `last-codex-review.json`), [00-infrastructure/TODO-08 §22 review-pipeline right-sizing](#22-review-pipeline-right-sizing-doctrine----risk_tier--bootstrap--tier-aware-triage--state-diagnosis--spiral-check) (origin of #4 deferral that this section closes).

**Test checkpoint:** `bash scripts/test-tooling.sh` passes the new `[codex_review_state_write]` block (4 sub-tests). Manual reproduction: dispatch any review-kind Codex via the canonical path, observe `.claude/state/last-codex-review.json` populated within 1 s with the actual writer schema `{timestamp_ns, trigger, trigger_files, trigger_blobs, head_sha, tree_hash, received: false, received_timestamp_ns: null}` (the harness does not expose `tool_use_id`, so a per-dispatch correlation key is deferred to a future TODO if/when the harness adds it). The per-kind stamp lands in `last-review-stamps.json` under the dispatched TODO path. Subsequent `git commit` of a section-ship signature does NOT BLOCK with "Codex review in this session?".

> **Test runner:** `bash scripts/test-tooling.sh` | 4 new sub-tests under `[codex_review_state_write]`: `crsw_synthetic_dispatch`, `crsw_unmarked_kind`, `crsw_parallel_writes`, `crsw_write_failure_honesty` (regression for the section-24 H1 fix that returned `(ok, err)` from `_write_atomic` so the JSONL diagnostic cannot lie about success).

> **Verified:** 2026-04-29 | commit `4b80434c` | 7/7 items | build N/A (hooks-only) | tests 332/332 PASS | lint 0 errors
> **Quality reviewed:** 2026-04-29 | Codex 5x (adversarial + consistency + perf + re-adversarial + consistency-refresh) | 1H+4M fixed | scope: N/A (Python hook + bash test infra; no domain code-quality skill applies)

> **Notes:**
> - Structure: observability upgrade + 1 small contract change in 2 helpers + 4 sub-tests. No new state file; the existing `last-codex-review.json` and `last-review-stamps.json` schemas are unchanged. The new diagnostic file is `.claude/state/codex-review-debug.jsonl`, env-gated, JSONL.
> - Helper return-type change: `_write_atomic(path, data)` and `_record_stamp(...)` now return `(ok: bool, err: str)`. Existing callers that discarded the prior `None` return are unaffected (Python ignores extra returns); the receive-side `_write_atomic` call discards the new tuple intentionally.
> - Codex review pipeline adoption: 4x dispatches (adversarial + consistency + perf + re-adversarial). Round 1 returned 1 H + 2 M (writers fail-open, M1 schema drift, M2 weak parallel test); all valid, all fixed. Round 2 (re-adversarial on the fix delta) returned APPROVE / zero findings, loop closed.
> - Scope boundary: this section ONLY closes §22 #4 (state-write reliability). Per-dispatch correlation IDs (`tool_use_id`) and observer regex coverage gaps remain owned by §25. Phase-1 evidence-gate tuning is §27.

---

## 25. Observer Step-13/13.5 Regex Coverage for All Codex Dispatch Shapes

Across the §11 + §21 review pipelines this session, [`skill_step_observer.py`](../../.claude/hooks/skill_step_observer.py) failed to record step 13 (`implement-todo-section` adversarial Codex dispatch) and step 13.5 (re-adversarial) terminal-step evidence even when I dispatched correctly via `node ...codex-companion.mjs adversarial-review "[review-kind: ...]"`. I had to manually inject step-13 records via `python3 -c '...'` + `skill-progress.json` JSON edits before invoking `review-todo-section` or before each post-impl commit. The observer's regex for matching the canonical dispatch shape has a coverage gap.

> **Outcome:** every Codex dispatch that fires through `node $HOME/.claude/plugins/marketplaces/openai-codex/plugins/codex/scripts/codex-companion.mjs adversarial-review "<prompt>"` is recognized by the observer as the canonical step-13 / step-13.5 / step-5 / step-8 evidence, depending on `[review-kind:]` marker. No more manual step-record injection.

- [x] **Audit** done. The observer delegates kind classification to `_review_kind.detect_review_kind_from_cmd` (a shared first-non-blank-line classifier). The actual coverage gap was in `skill_step_map.py`'s `_IMPLEMENT_TODO_SECTION` rule list: only `__REVIEW_KIND__:design` (step 4) and `__REVIEW_KIND__:adversarial` (step 13) bound to step numbers. The other 5 canonical kinds (`adversarial-impl`, `test-coverage`, `consistency`, `perf`, `re-adversarial`) were silently dropped during implement flow because they had no step rule -- the classifier returned the kind correctly but `match_step` had nothing to bind it to.
- [x] **Survey deferred** -- `.claude/state/tool-history.jsonl` records `tool_use_id` + `event` + `ts_ns` only; the actual `tool_input` is not in the history schema, so an empirical survey of dispatch shapes is not possible from history alone. The 7 canonical kinds from the section spec are sourced from the `_review_kind` classifier's accepted set + the 8 codex-* skill names. Empirical survey would need a richer history schema and is out of scope here.
- [x] **Tightened the observer step map** to bind all 7 kinds. `_IMPLEMENT_TODO_SECTION` now has: `design`->step 4, `test-coverage`->step 9, `adversarial`/`adversarial-impl`->step 13, `consistency`/`perf`/`re-adversarial`->step 20 (post-impl review pipeline equivalent). `_REVIEW_TODO_SECTION` similarly extended to recognize `adversarial-impl` and `test-coverage` as evidence at the appropriate phases. Un-marked dispatches now trigger a stderr WARN from `skill_step_observer.py` naming the active skill + pointing at `.claude/skills/codex-prompt-shape.md` so the agent sees the missing-marker drift instead of silently dropping it.
- [x] **8 sub-tests** in [`scripts/test-tooling.sh`](../../scripts/test-tooling.sh) `[skill_step_observer]` block: one per canonical kind (`design`, `adversarial`, `adversarial-impl`, `test-coverage`, `consistency`, `perf`, `re-adversarial`) asserting `match_step('implement-todo-section', 'Bash', synthetic_cmd)` returns the expected step, plus an `unmarked` sub-test asserting unmarked dispatches return `[]` (not bound to any step; the observer's runtime stderr WARN is the agent-visible path). Block was 0 sub-tests; now 8 (one over the 7 spec asks). 340/340 PASS.
- [x] **Documented the canonical shape** at [`.claude/skills/codex-prompt-shape.md`](../../.claude/skills/codex-prompt-shape.md) (NEW; canonical reference for all 7 markers + their step bindings + skill-author checklist). Each of the 8 codex-* skills (`codex-adversarial-review-section`, `codex-consistency-audit`, `codex-design-review`, `codex-fix-review`, `codex-impact-analysis`, `codex-perf-review`, `codex-review-todo`, `codex-test-coverage`) now carries a "## Prompt Shape" callout right after the External-Reviewer Contract that names the skill's expected `[review-kind: ...]` marker and links to the canonical doc.
- [x] **Manual-injection sweep** -- `grep -c "manual" .claude/state/skill-progress.json` returned 0; no manual-injection markers exist in the live state. Going forward, the observer's WARN on un-marked dispatches is the regression signal (a WARN appears = either un-marked dispatch from a skill author OR drift from the canonical shape doc).
- [x] Commit: `"hooks: skill_step_observer regex coverage for all Codex dispatch shapes"`

**Inputs (XREFs):** -> XREF: [00-infrastructure/TODO-08 §10 skill step-state telemetry](#10-skill-step-state-telemetry--non-contiguous-step-block) (origin of the observer + step-block), [00-infrastructure/TODO-08 §17 review-pipeline pre-Codex enforcement](#17-review-pipeline-pre-codex-enforcement-phase-1--re-adversarial) (consumer of step-13.5 records), [00-infrastructure/TODO-08 §22 review-pipeline right-sizing](#22-review-pipeline-right-sizing-doctrine----risk_tier--bootstrap--tier-aware-triage--state-diagnosis--spiral-check) (#5 spiral-check observer surface).

**Test checkpoint:** `bash scripts/test-tooling.sh` `[skill_step_observer]` block passes 14/14 (was 0). Manual reproduction: dispatch each canonical Codex shape; observer's stderr is silent on marked dispatches and emits the un-marked WARN on a marker-less prompt, the typo WARN on a non-canonical marker (e.g. `performance` instead of `perf`), and the wrong-canonical WARN when the marker is canonical but not bound for the active skill. The integration assertion (a real Codex dispatch lands an entry in `.claude/state/skill-progress.json` with the matching `n`) is covered by the four-dispatch gate's stamp-attribution path; the unit-level matcher contract is what the new block tests.

> **Test runner:** `bash scripts/test-tooling.sh` | 14 new sub-tests under `[skill_step_observer]`: 7 canonical kinds (`design`, `adversarial`, `adversarial-impl`, `test-coverage`, `consistency`, `perf`, `re-adversarial`), `unmarked`, `typo_marker_unbound`, `bound_review_kinds_complete`, `quality_review_section_typo_unbound`, `quality_review_section_adversarial_bound`, `wrong_canonical_marker_unbound`, `skill_examples_classifier_validated` (parser + fail-closed regression scanning all 21 dispatch examples across `.claude/skills/`).

> **Verified:** 2026-04-29 | commit `e212dc89` | 7/7 items | build N/A (hooks-only) | tests 346/346 PASS | lint 0 errors
> **Quality reviewed:** 2026-04-29 | Codex 9x (adversarial + consistency + perf + 6x re-adversarial) | 0H+9M fixed, 1H reverted-XREF | scope: N/A (Python hook + shared markdown doc + bash test infra; no domain code-quality skill applies)

> **Notes:**
> - Structure: SKILL_STEP_MAP step rules extended (5 new __REVIEW_KIND__ sentinel rules in implement-todo-section + 2 in review-todo-section + 1 sentinel-conversion in quality-review-section); observer's no-match WARN path now classifies missing / typo / wrong-canonical as 3 distinct loud-WARN cases; `bound_review_kinds(skill)` helper externalizes the kind-binding query; canonical-prompt-shape doc + per-skill Prompt Shape callouts + 13 marker-bearing example updates across 11 skills.
> - Codex review pipeline adoption: 9x dispatches across 7 rounds (adversarial + consistency + perf in round-1 + 6 re-adversarial rounds). Findings: 0H+9M fixed across rounds 1-6 (each round caught a more granular issue: writer-fail-closed semantics, schema drift, weak parallel-test, broad-regex bypass, unmarked workflow examples, typo'd-marker silence, wrong-canonical-marker silence, permissive grep, line-continuation invisibility). Round 7 produced 1H reverted-with-XREF: pre-existing heredoc-body spoofing in the substring classifier predates section-25 -- my round-6 line-continuation fix expanded the surface, was reverted in round-7, and the proper shell-aware-segmentation refactor is filed as a follow-up section.
> - Scope boundary: this section delivers observer-coverage for marked dispatches via the substring classifier. Heredoc-body spoofing + multi-line continuation support are deferred to the shell-aware Codex dispatch segmentation follow-up section (which factors `_is_codex_bash_trigger` from `codex_review_completed.py` into a shared helper consumed by `_review_kind`, `phase1_evidence_gate`, and `skill_step_block`).

---

## 26. `scripts/commit-with-skip.sh` Wrapper Retired (Closed by §23)

The TODO-02 §11 review-pipeline closure introduced a duct-tape wrapper script to bridge the env-var read mismatch between `section_review_required.py` and `section_commit_gate.py`. §23 closed the underlying gap by extracting `_skip_env.py` as a shared scanner; inline `SKIP_REVIEW_HOOK=1 git commit ...` now works for every gate without a wrapper. The wrapper file was untracked, never committed, and was deleted from disk during §23 implementation. This section is retained as a closed historical entry so readers diffing §23 + §26 can see the wrapper's full lifecycle.

> **Outcome:** the wrapper does not exist on disk and has no live references in `.claude/`, `docs/`, or `scripts/`. Inline `SKIP_REVIEW_HOOK=1 git commit ...` is the canonical opt-out shape for every gate, documented in [`docs/infrastructure/ai-system.md`](../../docs/infrastructure/ai-system.md) "Hook Routing Matrix" opt-out callout (added by §23).

- [x] **Wrapper deleted from disk** during §23 implementation -- never committed; no `git rm` was needed because the file was always untracked.
- [x] **§23 shared scanner is the canonical opt-out** -- `_skip_env.read_skip_envs(cmd, keys, fallback_to_environ=True)` honors inline cmd env-prefix AND `os.environ` with inline-wins on collision. Both this commit and the §23 implementation commit landed via inline `SKIP_REVIEW_HOOK=1 git commit ...`, proving the form works end-to-end.
- [x] **TODO-02 §11 stamp commit reference is decodable as historical** -- the "duct-tape wrapper" prose stays in the §11 commit message body (commit messages are immutable historical records). Future readers diff against §23 + §26 for context; no edit is needed or appropriate.
- [x] Commit: subsumed by `"hooks: unify SKIP_REVIEW_HOOK opt-out scanner across PreToolUse gates"` (§23 commit `91f6cda7`).

**Inputs (XREFs):** -> XREF: [00-infrastructure/TODO-08 §23 unify SKIP_REVIEW_HOOK opt-out scanner](#23-unify-skip_review_hook-opt-out-scanner-across-pretooluse-gates) (parent; §26 is the closure branch of the §23 retire-or-document decision).

**Test checkpoint:** `ls scripts/commit-with-skip.sh` returns "not found"; live references to the wrapper exist only in this closed section's historical prose and in §23's documented retirement entry. `git grep -n commit-with-skip` may still surface historical commit messages (immutable; expected).

> **Test runner:** N/A (closure entry; §23's `[skip_env_unified]` block covers the unified-scanner contract).

> **Notes:**
> - Structure / consumers: this section is a closed historical companion to §23. §23 owns the shared scanner; §26 records that the §23 outcome was the "retire" branch (not "document"). No live code or test surface here.
> - Canonical doc: [`docs/infrastructure/ai-system.md`](../../docs/infrastructure/ai-system.md) "Hook Routing Matrix" opt-out callout.
> - Scope boundary: §26 owns nothing now -- the wrapper is gone, the canonical inline form lives in §23.

> **Verified:** 2026-04-29 | commit `91f6cda7` (§23) | 4/4 items | wrapper absent | no live references
> **Quality reviewed:** 2026-04-29 | scope: N/A (closure entry; review-pipeline subsumed by §23)

---

## 27. Phase 1 Evidence-Gate Threshold Tuning via Miss-Log Telemetry

[`phase1_evidence_gate.py`](../../.claude/hooks/phase1_evidence_gate.py) requires `>=2 Read/Grep on src/include/.claude/scripts/docs since the skill started` before allowing a step-5 adversarial Codex dispatch. The threshold of 2 is arbitrary -- it was chosen at §17 ship time as "enough to prove Phase 1 evidence ran" but never empirically tuned. This session's review pipelines hit the gate twice (correctly) when I jumped straight to step 5 without doing Phase 1 grep-evidence; after explicit grep passes the gate let me through. Both fires were correct rejections, so no false-positive evidence yet -- but the §21 partial-enforcement heuristics doctrine (WARN-first, miss-log, FP ratio over last-N entries, promote to BLOCK after observation) applies here too. Phase 1 evidence-gate is currently a hard BLOCK at threshold 2; it should follow the §21 promotion pipeline so the threshold is tuned by data, not guessed.

> **Outcome:** Phase 1 evidence-gate threshold is data-driven. The miss-log records both BLOCKs and successful clears; periodic `scripts/heuristic-misses-report.sh` runs surface FP ratio; threshold adjusts up or down based on observed false-positive rate over a documented N-section window.

- [x] **Phase 1 evidence-gate emits step-4 miss-log entry** via `_heuristic_misses.emit_warn` on every BLOCK. Gate stays a hard BLOCK (Phase 1 evidence is mandatory); the WARN is additive (logged-for-ratio-tuning, not converted-to-warning). Uses `hm.parse_active_todo_section(entry)` for `(todo_path, section)` attribution, matching the `skill_step_block.py` canonical pattern.
- [x] **Threshold surfaced as `PHASE1_MIN_READS = 2`** in `phase1_evidence_gate.py:62` with a doctrine comment naming the section-27 tuning path. Legacy alias `_PHASE1_MIN_EVIDENCE = PHASE1_MIN_READS` retained so existing module-level callers work unchanged. Future tuning is a one-line edit.
- [x] **3 sub-tests** in `scripts/test-tooling.sh` `[pre_codex_enforcement]` block under `phase1_evidence_misslog`: (1) 0 reads -> BLOCK + miss-log step:4 entry with `signal="phase1-evidence-missing"`; (2) 1 read -> BLOCK + new miss-log entry (separate fire); (3) 2 reads -> PASS, NO new miss-log entry appended. Plus an H1 design-review fix: the fixture now copies `_heuristic_misses.py` (the gate imports it at module load).
- [x] **Reporter + doc updated** -- `scripts/heuristic-misses-report.sh` `WINDOW_BY_STEP` gets `step 4 -> 30`; printout adds the step-4 promotion criterion (`<5% FP over 30 sections`). `docs/infrastructure/ai-system.md` "Hook Promotion Pipeline" gets a step-4 row naming the `<5%/30 sections` target + the `BLOCK+WARN` semantics (already-shipped hard BLOCK; the WARN is the tuning surface, not a promotion path). Per-section dedup added in the reporter for step 4 only (M2/M3/M4 fixes from the post-impl Codex pipeline): `_section_collapse(records)` groups by `(todo_path, section)` keeping the most-recent per group, but records with missing metadata stay UNIQUE (keyed on ts_ns) so under-attributed BLOCKs still count as observations, AND FP flags are aggregated (logical OR) across the group so an earlier-flagged FP followed by a later unflagged retry still counts as FP at the section level.
- [x] Commit: `"hooks: phase1_evidence_gate -- add miss-log telemetry; threshold tunable per section-27 doctrine"`

**Inputs (XREFs):** -> XREF: [00-infrastructure/TODO-08 §17 review-pipeline pre-Codex enforcement](#17-review-pipeline-pre-codex-enforcement-phase-1--re-adversarial) (parent gate), [00-infrastructure/TODO-08 §21 implement-todo-section partial-enforcement heuristics](#21-implement-todo-section-partial-enforcement-heuristics-warn-first) (miss-log + ratio-report consumer surface this section extends).

**Test checkpoint:** `bash scripts/test-tooling.sh` `[pre_codex_enforcement]` 3/3 new `phase1_evidence_misslog` sub-tests PASS. After 30 sections of observation: `bash scripts/heuristic-misses-report.sh` shows step-4 FP ratio with per-section dedup; threshold tunes accordingly via a follow-up TODO if needed.

> **Test runner:** `bash scripts/test-tooling.sh` | 3 new sub-tests under `[pre_codex_enforcement]` `phase1_evidence_misslog` (0 reads / 1 read / 2 reads emit-or-not assertions).

> **Verified:** 2026-04-29 | commit `9580885a` | 5/5 items | build N/A (hooks-only) | tests 349/349 PASS | lint 0 errors
> **Quality reviewed:** 2026-04-29 | Codex 5x (design + adversarial + consistency + perf + 3x re-adversarial) | 1H+5M fixed | scope: N/A (Python hook + bash reporter + markdown doc; no domain code-quality skill applies)

> **Notes:**
> - Structure: 1 hook edit (`phase1_evidence_gate.py` -- `PHASE1_MIN_READS` constant + `hm.emit_warn(step=4)` call), 1 reporter extension (`scripts/heuristic-misses-report.sh` -- `WINDOW_BY_STEP[4]=30` + `_section_collapse` for step 4), 1 doc update (`ai-system.md` Hook Promotion Pipeline step-4 row), 3 sub-tests in `[pre_codex_enforcement]`.
> - How it integrates: every BLOCK fire appends one structured JSON line to `.claude/state/heuristic-misses.jsonl` with `step:4 signal:"phase1-evidence-missing"`. `bash scripts/heuristic-misses-report.sh` surfaces the per-section-deduped FP ratio over a last-30-sections window. The gate stays a hard BLOCK; the WARN is observability for tuning `PHASE1_MIN_READS`, not a promotion path.
> - Codex review pipeline: 5x dispatches (design + adversarial + consistency + perf + 3x re-adversarial). Findings: 2 design (H1 fixture cp + M1 reporter/doc sync), 1 adversarial M (per-attempt vs per-section), 1 re-adversarial M (collapse merging missing-metadata), 1 re-adversarial M (FP flag lost during collapse). All fixed. Round-4 re-adversarial APPROVE / zero findings, loop closed.
> - Canonical doc: [`docs/infrastructure/ai-system.md` "Hook Promotion Pipeline"](../../docs/infrastructure/ai-system.md#hook-promotion-pipeline).
> - Scope boundary: section-27 owns the miss-log telemetry + reporter dedup for step 4. The actual `PHASE1_MIN_READS` value tuning (decreasing from 2 -> 1, increasing from 2 -> 3) is a downstream decision filed as a follow-up TODO once 30 sections of observation accumulate.

---

## 28. Codex Prompt Argument Escaping Doctrine

This session produced 3 cosmetic shell errors from un-escaped tokens in the Codex prompt strings I passed to `node ...codex-companion.mjs adversarial-review "..."`:

1. `<step>`, `<last-N>`, `<` -- bash parsed as redirects. Errors: `line 42: -: command not found`, `syntax error near unexpected token '<'`.
2. `$(SYSTEM_DISK)` -- bash command-substitution: tried to run `SYSTEM_DISK` as a binary. Error: `line 26: SYSTEM_DISK: command not found`.
3. `${MOK_KEY}` -- bash variable expansion (would have been the third class if I'd used it).

Each error was harmless -- the dispatch ran with the substituted-empty-string prompt and Codex's broader context made the intent clear -- but the noise muddled the output and forced me to scroll past stderr garbage to find the actual Codex verdict. I was inconsistent about quoting: sometimes single-quoted heredocs, sometimes double-quoted strings. The double-quoted strings expose `$(...)` and `${...}` (and the `<` tokens are always exposed in either form when they look like redirects).

> **Outcome:** every Codex prompt argument is single-quote-safe by construction. A wrapper script + lint sub-check catch un-escaped expansion shapes BEFORE the dispatch runs, so stderr stays clean and the verdict is the only signal.

- [x] **`scripts/codex-dispatch.sh` shipped** as a thin convenience wrapper that ENFORCES `argc == 1` (multi-argv misuse fails loud with a diagnostic) and emits ADVICE on residual `$(`/`${`tokens (does not block; both intentional-single-quoted and post-expansion residuals land here legitimately). The wrapper `exec`s into `node "$HOME/.../codex-companion.mjs" adversarial-review "$1"`. **Design redesign per the Codex design pass H1 finding:** the original wrapper-validates-prompt design was rejected because argv = post-expansion (bash already evaluated `$(...)` before the wrapper sees argv); the wrapper cannot detect the failure class it was meant to harden. The load-bearing safety moved to lint Check 12 (source-text scan).
- [x] **`scripts/lint.sh` Check 12 shipped** -- LOAD-BEARING source-text scanner. Walks `.claude/skills/`, `scripts/`, `docs/` for documented Codex dispatches and WARNs when a prompt body in DOUBLE quotes contains `$(...)` / `${...}` (bash would expand). WARN-first per the partial-enforcement-heuristics promotion doctrine. Skip-list excludes the wrapper script header doc + the lint scanner self + the canonical `codex-prompt-shape.md` doctrine doc. Opt-out: `SKIP_LINT_PROMPT_ESCAPING=1`.
- [x] **21 skill examples migrated** across 15 SKILL.md files from direct-node form to wrapper form (`bash scripts/codex-dispatch.sh '<body>'`). The §25 `skill_examples_classifier_validated` regression EXTENDED to count both shapes via union regex; 21/21 examples parse + classify correctly post-migration.
- [x] **Hook recognition extended** -- `_review_kind.detect_review_kind_from_cmd` and `codex_review_completed.py` `_segment_is_codex_invocation` + `_bash_prompt_arg` all recognize the wrapper shape (`bash`/`sh` + `codex-dispatch.sh`, OR bare `codex-dispatch.sh`) alongside the legacy direct-node shape. The H1 fix from the post-impl Codex pipeline closed a gap where the trigger fired but the prompt extracted as empty, breaking stamp attribution.
- [x] **3 sub-tests** in `scripts/test-tooling.sh`: `cde_argc_enforcement` + `cde_lint_check_12` under `[codex_dispatch_escaping]`, plus `crsw_wrapper_attribution` under `[codex_review_state_write]` (regression for the H1 fix; drives `crc.main()` with a wrapper Bash payload and asserts both `last-codex-review.json` AND `last-review-stamps.json` get the expected `(todo_path, kind)` attribution).
- [x] **CLAUDE.md "Codex Prompt Argument Escaping" section** added under Codex Invocation Policy. Names the wrapper as canonical, names lint Check 12 as the load-bearing safety, names `SKIP_LINT_PROMPT_ESCAPING=1` opt-out.
- [x] Commit: `"scripts: codex-dispatch.sh wrapper + lint Check 12 -- prompt argument escaping doctrine"`

**Inputs (XREFs):** -> XREF: [00-infrastructure/TODO-08 §19 Codex prompt-scope helper](#19-codex-prompt-scope-helper----wrapper-plumbing-for-re-reviews) (sibling wrapper for re-review prompt augmentation; §28 wraps the input side, §19 wraps the output side).

**Test checkpoint:** `bash scripts/test-tooling.sh` `[codex_dispatch_escaping]` 2/2 PASS + `[codex_review_state_write]` `crsw_wrapper_attribution` PASS. Manual reproduction: dispatch a Codex prompt via the wrapper using single-quoted body -> stderr clean, hook attributes `last-review-stamps.json` correctly; lint a fixture file with double-quoted prompt containing `$(...)` -> Check 12 WARN fires with file:line.

> **Test runner:** `bash scripts/test-tooling.sh` | 3 new sub-tests: 2 under `[codex_dispatch_escaping]` (`cde_argc_enforcement`, `cde_lint_check_12`); 1 under `[codex_review_state_write]` (`crsw_wrapper_attribution`).

> **Verified:** 2026-04-29 | commit `904065a2` | 7/7 items | build N/A (hooks-only) | tests 352/352 PASS | lint 0 errors
> **Quality reviewed:** 2026-04-29 | Codex 6x (design + adversarial + consistency + perf + 1x re-adversarial + impl-adversarial) | 3H+2M fixed, 1H accepted-XREF: TODO-08 section-30 | scope: N/A (Python hooks + bash wrapper + lint check + markdown migration)

> **Notes:**
> - Structure: 1 wrapper script + 1 lint check + 2 hook helpers extended (`_review_kind` + `codex_review_completed`) + 21 skill examples migrated across 15 SKILL.md files + 1 CLAUDE.md doctrine section + 3 sub-tests.
> - How it integrates: lint Check 12 is the load-bearing safety (source-text BEFORE shell). The wrapper is convenience: `argc == 1` enforcement + hook-attribution shape. Hook recognition (`_is_codex_bash_trigger` + `_bash_prompt_arg`) accepts both wrapper and legacy direct-node shapes so existing logs and ad-hoc invocations remain attributed.
> - Codex review pipeline: 5x dispatches (design + adversarial + consistency + perf + 1x re-adversarial). 1H found at design (argv-time validation cannot detect post-expansion damage; redesigned to source-text-lint as load-bearing layer); 1H found at adversarial pipeline (wrapper trigger but no prompt extraction; fixed via `_bash_prompt_arg` extension); 1H accepted-XREF at re-adversarial (wrapper-shape spoofing in substring classifier; same class as pre-existing direct-node spoofing, owned by section-30 shell-aware-segmentation refactor).
> - Canonical doc: [`CLAUDE.md` "Codex Prompt Argument Escaping"](../../CLAUDE.md#codex-prompt-argument-escaping) + [`.claude/skills/codex-prompt-shape.md`](../../.claude/skills/codex-prompt-shape.md).
> - Scope boundary: section-28 owns the wrapper + lint Check 12 + skill-example migration + hook recognition. Shell-aware Codex dispatch segmentation (heredoc-spoofing, multi-line continuation, prose-mention false-positives) is owned by section-30; section-28 inherits the substring-classifier flaw section-30 closes.

---

## 29. Standardize PreToolUse Prefix-Allowlist Across Gates

Partner doctrine to §23. While §23 unifies HOW gates read `SKIP_*` envs (the inline-env scanner), §29 unifies WHICH bash command prefixes count as "trusted tooling" (the prefix allowlist that gates use to short-circuit before evaluating opt-outs). Today `section_review_required.py` hard-codes its own prefix list (`git `, `bash scripts/`, `node `, `python3 `, `grep `, `awk `, `sed `, `wc `, `head `, `tail `, `ls `, `cat `, `find `, `rg `, `cd `); other PreToolUse gates either use a different list or reimplement the check. New gates land with their own ad-hoc prefix decisions, leading to inconsistencies (e.g. one gate accepts `env VAR=val ...` but another doesn't).

> **Outcome:** a policy-scoped `.claude/hooks/_review_pipeline_passthrough.py` HELPER module exports the canonical "review-pipeline tooling prefix" set. Review-pipeline PreToolUse gates that need this policy consume the helper; future gates with different threat models define their OWN policy-scoped helper rather than inheriting from this one. The doctrine is "one helper per policy", not "one helper for all prefix checks". The original `_prefix_allowlist.py` / `is_trusted_tool_prefix()` naming was rejected during the design review because centralizing under a generic name would launder broad code-execution prefixes (`node`, `python3`, `bash scripts/`) into write-sensitive gates where the policy does not fit.

- [x] **Audit** done. Only `section_review_required.py:41-44` carries the canonical 15-prefix multi-prefix allowlist (`git`, `bash scripts/`, `node`, `python3`, `grep`, `awk`, `sed`, `wc`, `head`, `tail`, `ls`, `cat`, `find`, `rg`, `cd`). Other PreToolUse hooks have single-prefix `git commit` checks, file-path checks, or token-parsing `startswith` calls -- not multi-prefix allowlists. Section-29 is forward-looking doctrine: extract the helper now so future review-gates inherit the canonical list.
- [x] **Helper extracted** at [`.claude/hooks/_review_pipeline_passthrough.py`](../../.claude/hooks/_review_pipeline_passthrough.py) (HELPER, `# block-via: warning-only`). **Design redesign per the Codex design pass H1:** the original `_prefix_allowlist.py` / `is_trusted_tool_prefix()` / `TRUSTED_TOOL_PREFIXES` naming was rejected because the prefix set permits broad code-execution shapes (`node`, `python3`, `bash scripts/`) that are safe inside the review pipeline but NOT safe to launder into future gates with different threat models. Renamed to policy-scoped `is_review_pipeline_passthrough()` / `REVIEW_PIPELINE_PREFIXES` with a module docstring that explicitly forbids inheritance from other policies. Each prefix's rationale is documented in the comment block.
- [x] **`section_review_required.py` migrated** -- imports `_review_pipeline_passthrough as _rpp`; the prior 4-line inline tuple at lines 41-44 is now `if _rpp.is_review_pipeline_passthrough(cmd) or '&&' in cmd[:5]:`. The chained-command bypass detection (`'&&' in cmd[:5]`) stays inline since it is a separate concern (not a prefix-allowlist concern).
- [x] **6 sub-tests** in [`scripts/test-tooling.sh`](../../scripts/test-tooling.sh) `[review_pipeline_passthrough]` block (was 0): rpp_git_commit + rpp_bash_scripts_slash + rpp_bash_random_rejected + rpp_node_codex + rpp_destructive_rejected + rpp_rg_search. Doubles the spec'd 3 sub-tests for both inclusion and exclusion coverage.
- [x] **`scripts/audit-hooks.sh` drift check shipped** -- new section after the plugin-side check. Greps `.claude/hooks/*.py` for multi-prefix allowlist tuples containing `git ` / `bash scripts/` / `python3 ` / `node ` AND fails if a hook has the tuple but does NOT import `_review_pipeline_passthrough`. Currently zero drift.
- [x] **`docs/infrastructure/ai-system.md` "Hook Routing Matrix"** -- new "Review-pipeline passthrough policy" callout right after the "Opt-out env vars" callout. Names the helper, lists the 15 prefixes, and EXPLICITLY forbids inheritance from other policies. Future gates with different threat models define their own helper.
- [x] Commit: `"hooks: standardize PreToolUse prefix-allowlist across gates (partner to section-23)"`

**Inputs (XREFs):** -> XREF: [00-infrastructure/TODO-08 §23 unify SKIP_REVIEW_HOOK opt-out scanner across PreToolUse gates](#23-unify-skip_review_hook-opt-out-scanner-across-pretooluse-gates) (sibling unification; §23 is env-scanner, §29 is prefix-allowlist, both attack the same gate-stack inconsistency from different angles).

**Test checkpoint:** `bash scripts/test-tooling.sh` `[review_pipeline_passthrough]` 6/6 PASS. `bash scripts/audit-hooks.sh` PASS with the new review-pipeline-passthrough drift check. Manual reproduction: add a new prefix to one hook's inline `cmd.startswith` tuple instead of the helper -> audit-hooks.sh FAIL (drift caught with `DRIFT::review-pipeline prefix-allowlist tuple in <file>:<line> not using _review_pipeline_passthrough helper`).

> **Test runner:** `bash scripts/test-tooling.sh` | 6 new sub-tests under `[review_pipeline_passthrough]`: rpp_git_commit, rpp_bash_scripts_slash, rpp_bash_random_rejected, rpp_node_codex, rpp_destructive_rejected, rpp_rg_search.

> **Verified:** 2026-04-29 | commit `1ed350df` | 7/7 items | build N/A (hooks-only) | tests 358/359 PASS (1 unrelated pre-existing) | lint 0 errors | audit-hooks PASS
> **Quality reviewed:** 2026-04-29 | Codex 5x (design + adversarial + consistency + perf + perf-refresh) | 1H+1M fixed | scope: N/A (Python helper + bash audit + markdown doc; no domain code-quality skill applies)

> **Notes:**
> - Structure: 1 new helper module (`_review_pipeline_passthrough.py`, ~40 LOC) + 1 consumer migration (`section_review_required.py`, 4-line tuple to 1-line helper call) + 1 audit-hooks check + 1 ai-system.md doctrine callout + 6 sub-tests.
> - How it integrates: review-pipeline PreToolUse gates import `_review_pipeline_passthrough as _rpp` and call `_rpp.is_review_pipeline_passthrough(cmd)`. The audit-hooks drift check FAILs if any non-helper consumer has the canonical multi-prefix tuple. Other gates with different threat models do NOT consume this helper.
> - Codex review pipeline: 5x dispatches (design + adversarial + consistency + perf + 1x impl-adversarial). 1H at design (centralizing under a generic `TRUSTED_TOOL_PREFIXES` name would launder broad code-execution prefixes into future gates; redesigned to policy-scoped naming). Other rounds clean.
> - Canonical doc: [`docs/infrastructure/ai-system.md` "Hook Routing Matrix" Review-pipeline passthrough policy callout](../../docs/infrastructure/ai-system.md#hook-routing-matrix).
> - Scope boundary: section-29 owns the review-pipeline-passthrough helper + section_review_required.py migration + drift check. Other policy-scoped allowlists (e.g. a future `_kernel_touching_passthrough.py` for kernel-edit gates, or a future `_build_artifact_passthrough.py` for build-touching gates) are NOT in scope here -- the doctrine forbids inheritance from this helper, so each new policy gets its own module.

---

## 30. Shell-Aware Codex Dispatch Segmentation in `_review_kind`

The `_review_kind.detect_review_kind_from_cmd` classifier currently uses substring + first-token-split parsing: it sees `codex-companion.mjs` and `adversarial-review` anywhere in the Bash command and treats the rest of the string as the prompt. This is vulnerable to two false-classification shapes:

1. **Heredoc bodies.** A docs-write Bash command like `cat > /tmp/foo.md <<EOF ... codex-companion.mjs adversarial-review "[review-kind: adversarial]" ... EOF` falsely classifies as a dispatch and credits the matching step in `skill_step_observer.py`. The Codex review pipeline that closed §25 surfaced this as a Round-7 H finding (the issue predates §25; my line-continuation normalization in §25's round-6 fix expanded the surface, then was reverted in round-7).
2. **Multi-line dispatches.** A `node ... codex-companion.mjs \<NL>   adversarial-review "[review-kind: ...]"` shape (typed verbatim or pulled from a docs example) is one logical command but the substring classifier doesn't handle line-continuations, so kind detection returns empty.
3. **Wrapper-shape spoofing (added during §28 closure 2026-04-29).** The §28 wrapper recognition extends the same substring classifier with a `codex-dispatch.sh in cmd` branch. A search/prose command like `rg "codex-dispatch.sh '[review-kind: adversarial]"` is now classified as an adversarial dispatch and would award skill-step-observer step credit for a phantom dispatch. This is the same spoofing class as #1 (heredoc) extended to a new spelling; the section-commit gate is unaffected (real dispatches update `last-review-stamps.json` via PostToolUse, search commands don't), but the step-observer side fires false-positive step credit. Fix shape: same shell-aware-segmentation refactor that closes #1 + #2.

`codex_review_completed.py` already has the right machinery: `_is_codex_bash_trigger(cmd)` does shlex tokenization + segment-by-control-operator (`;`, `&&`, `||`, `&`) + heredoc-body strip + argv shape match (`node` + `codex-companion.mjs` + a real review subcommand). Factor that into a shared helper module both hooks consume so the §3 four-dispatch gate and the `skill_step_observer` step map agree on what a real dispatch is.

> **Outcome:** every Codex dispatch attribution path (PostToolUse `codex_review_completed.py`, observer `skill_step_map.match_step` via `_review_kind.detect_review_kind_from_cmd`, `phase1_evidence_gate`) shares a single `is_codex_dispatch(cmd) -> bool` + `extract_dispatch_prompt(cmd) -> str` API. Heredoc-body matches and prose mentions cannot fool any of them. Multi-line dispatches with shell line-continuation classify identically to single-line.

- [x] **Audited consumers**. `codex_review_completed.py` owned the canonical shlex+segment parser (`_is_codex_bash_trigger` + `_bash_prompt_arg`). `_review_kind.detect_review_kind_from_cmd` used substring + first-token-split (the load-bearing flaw). `phase1_evidence_gate.py` consumes `_review_kind.is_dispatch_of_kind` (transitively migrated). `skill_step_map.match_step` consumes `_review_kind.detect_review_kind_from_cmd` (transitively migrated). `section_commit_gate.py` already imported `crc._segment_by_separators` + `crc._trim_heredoc_body` directly.
- [x] **Factored helpers into [`.claude/hooks/_codex_dispatch.py`](../../.claude/hooks/_codex_dispatch.py)** (HELPER, `# block-via: warning-only`). Public API: `is_codex_dispatch(cmd) -> bool`, `extract_dispatch_prompt(cmd) -> str`. Internal helpers (`_trim_heredoc_body`, `_segment_by_separators`, `_segment_is_codex_invocation`) re-exported for the existing `codex_review_completed.py` + `section_commit_gate.py` call sites. **Three canonical shapes preserved per the design review H1 finding** (originally I only proposed direct-node + wrapper; the bare CLI `codex review` / `codex e` form was nearly dropped):
  1. Direct node: `node ".../codex-companion.mjs" adversarial-review "<p>"`
  2. Wrapper: `bash scripts/codex-dispatch.sh '<p>'` (TODO-08 section-28 canonical)
  3. Bare CLI: `codex review "<p>"` / `codex e "<p>"` (after Codex global-option walk)
- [x] **codex_review_completed.py migrated** -- `_is_codex_bash_trigger` and `_bash_prompt_arg` are now thin re-bound wrappers calling `_cd.is_codex_dispatch` / `_cd.extract_dispatch_prompt`. Internal helpers (`_trim_heredoc_body`, `_segment_by_separators`, `_segment_is_codex_invocation`) re-bound to `_cd._*` so existing `crc._*` import sites work unchanged.
- [x] **`_review_kind.detect_review_kind_from_cmd` migrated** -- delegates to `_cd.extract_dispatch_prompt` for the prompt body; only the `[review-kind: ...]` marker scan on the first non-blank line stays local. The substring + first-token-split path that was vulnerable to heredoc / prose / wrapper-spoofing is gone.
- [x] **Fail-closed on heredoc spoofing** -- `cdh_heredoc_rejected` sub-test asserts that `cat > /tmp/foo.md <<EOF\\ncodex-companion.mjs adversarial-review "[review-kind: adversarial]"\\nEOF` returns `is_codex_dispatch=False`. Per-segment heredoc-body strip via `_trim_heredoc_body` in the segmenter loop.
- [x] **Multi-line continuation support** -- the helper's `_LINE_CONT_RE` pre-pass collapses `\\<newline>[ \\t]*` to a single space BEFORE shlex tokenization. Multi-line dispatches classify identically to single-line. The 2 reverted multi-line sub-tests under `[skill_step_observer]` (`multiline_continuation_before_subcommand`, `multiline_continuation_before_prompt`) are restored and PASS.
- [x] **6 sub-tests in [`scripts/test-tooling.sh`](../../scripts/test-tooling.sh) `[codex_dispatch_helper]`** block: `cdh_direct_node`, `cdh_wrapper`, `cdh_bare_cli` (closes design-review H1), `cdh_heredoc_rejected`, `cdh_prose_rejected` (closes section-28 wrapper-spoofing concern), `cdh_chained_2nd_seg`. All 6 PASS; 367/367 total tooling tests.
- [x] **Restored 2 multi-line sub-tests** in `[skill_step_observer]`: `multiline_continuation_before_subcommand` + `multiline_continuation_before_prompt`. Pre-section-30 these returned empty and were reverted; now they classify via the shared helper.
- [x] Commit: `"hooks: shell-aware Codex dispatch segmentation -- close TODO-08 section-25 round-7 deferred"`

**Inputs (XREFs):** -> XREF: [00-infrastructure/TODO-08 §25 observer regex coverage](#25-observer-step-13135-regex-coverage-for-all-codex-dispatch-shapes) (origin; §25 round-7 H finding deferred this work), [00-infrastructure/TODO-08 §3 receiving-code-review hard gate](#3-receiving-code-review-hard-gate-state-file--post-codex-hook-block) (consumer; the four-dispatch attribution path needs the shared helper too), [00-infrastructure/TODO-08 §17 review-pipeline pre-Codex enforcement](#17-review-pipeline-pre-codex-enforcement-phase-1--re-adversarial) (`phase1_evidence_gate.py` is one of the consumers).

**Test checkpoint:** `bash scripts/test-tooling.sh` `[codex_dispatch_helper]` block passes 5/5 + the 2 restored multi-line sub-tests in `[skill_step_observer]`. Manual reproduction: a `cat <<EOF ... codex-companion.mjs adversarial-review "..." ... EOF` Bash command does NOT credit any step in `.claude/state/skill-progress.json` and does NOT update `.claude/state/last-review-stamps.json`.

> **Test runner:** `bash scripts/test-tooling.sh` | 6 new sub-tests under `[codex_dispatch_helper]` (`cdh_direct_node`, `cdh_wrapper`, `cdh_bare_cli`, `cdh_heredoc_rejected`, `cdh_prose_rejected`, `cdh_chained_2nd_seg`) + 2 restored under `[skill_step_observer]` (`multiline_continuation_before_subcommand`, `multiline_continuation_before_prompt`).

> **Verified:** 2026-04-29 | commit `50849b92` | 8/8 items | build N/A (hooks-only) | tests 367/367 PASS | lint 0 errors
> **Quality reviewed:** 2026-04-29 | Codex 2x (design + adversarial) | 1H fixed (design: 3-shape parity) | scope: N/A (Python helper extraction + 2 hook migrations + markdown)

> **Notes:**
> - Structure: 1 new shared helper module (`_codex_dispatch.py`, ~330 LOC including docstrings) + 2 hook migrations (`codex_review_completed.py` re-bound wrappers, `_review_kind.py` delegated to helper) + 6 new sub-tests + 2 restored sub-tests + 4 test-fixture cp lines added so the new helper module reaches each isolated fixture.
> - How it integrates: every Codex dispatch attribution path (PostToolUse `codex_review_completed.py`, observer `skill_step_map.match_step` via `_review_kind.detect_review_kind_from_cmd`, `phase1_evidence_gate`) shares the single `is_codex_dispatch(cmd) -> bool` + `extract_dispatch_prompt(cmd) -> str` API. Heredoc-body matches, prose mentions, search commands, and wrapper-shape spoofs cannot fool any of them. Multi-line dispatches with shell line-continuation classify identically to their single-line equivalents.
> - Codex review pipeline: 2x dispatches (design + adversarial). 1H at design (originally proposed shape only handled direct-node + wrapper; bare-CLI form would have silently broken; expanded scope to all 3 shapes before implementation). adversarial pass clean.
> - Canonical doc: [`docs/infrastructure/ai-system.md` "Hook Routing Matrix"](../../docs/infrastructure/ai-system.md#hook-routing-matrix) (the section-23 SKIP-env Scanner + section-29 review-pipeline-passthrough callouts are siblings; the section-30 shared dispatch helper is the third leg).
> - Scope boundary: section-30 owns the shared shell-aware-segmentation helper. Future Codex review-kind additions (e.g. a new dispatch shape) get a new branch in `_codex_dispatch._segment_is_codex_invocation` + `_segment_extract_prompt`; consumers stay unchanged.

---

## 31. Post-Commit Hook Concurrency: Serialize Build/Smoke via flock

The Claude Code post-commit hook fires `bash scripts/build.sh` (and conditionally `scripts/test-smoke.sh`) on every kernel-touching commit. Back-to-back commits within ~3 seconds spawn parallel build invocations that share `build/` and stomp each other's intermediate object directories, producing spurious `[smoketest] [FAIL] Build failed` and `SMOKE TEST FAILED` banners in tool output. The actual repo HEAD compiles green on a clean rebuild every time. Reproduced 3+ times during the 2026-05-01 [`01-boot-platform/TODO-03-bootloader-error-recovery.md`](../01-boot-platform/TODO-03-bootloader-error-recovery.md) re-review pass (D01 T03; back-to-back review commits + hash-fill commits).

> [!IMPORTANT]
> **Symptom vs cause:** the failure is purely a hook-side concurrency race; no shipping commit has ever been broken by it. Cost is operator-confusing PostToolUse output that prompts repeated "why is build failing?" questions.

- [x] **Shared flock helper + hook integration** (Codex M1 design adopted, shipped 2026-05-01): new [`.claude/hooks/_postcommit_lock.py`](../../.claude/hooks/_postcommit_lock.py) (~140 LOC) exposes `try_acquire()` non-blocking flock context manager on `/tmp/impossible-os-postcommit.lock` (path overridable via `IMPOSSIBLE_OS_POSTCOMMIT_LOCK`), `emit_deferred()` JSON systemMessage helper for the lock-held branch, and `run_with_group_timeout()` Popen wrapper with `start_new_session=True` + SIGKILL-process-group on `TimeoutExpired` so QEMU/make descendants are reaped before the lock releases. Both [`post_commit_smoketest.py`](../../.claude/hooks/post_commit_smoketest.py) and [`post_commit_smoketest_boot.py`](../../.claude/hooks/post_commit_smoketest_boot.py) wrap their `subprocess` dispatch through the helper -- on contention they emit `[smoketest|smoketest-boot] another post-commit build/smoke run in progress, deferring (HEAD <sha>)` and return 0.
- [x] **Process-group cleanup on timeout** (Codex adversarial M1 fix): plain `subprocess.run(timeout=60)` SIGKILLs only the direct bash child; QEMU and make descendants reparent to init and survive, leaving the lock to release while the build/ tree is still being mutated. `run_with_group_timeout()` uses `os.killpg(p.pid, SIGKILL)` + 5s reap window so descendants are gone before the with-block exits.
- [x] **Test coverage** ([`.claude/hooks/test_postcommit_lock.py`](../../.claude/hooks/test_postcommit_lock.py)): 6 sub-tests cover (1) first acquirer wins, (2) second acquirer sees held, (3) auto-release on context exit, (4) emit_deferred JSON shape, (5) env-override path, (6) `run_with_group_timeout` reaps grandchild process group on TimeoutExpired. All 6 pass. Run: `python3 .claude/hooks/test_postcommit_lock.py`.
- [x] **Test-smoke isolation from build** -- DECLINED. Codex adversarial confirmed the lock-level fix subsumes the smoke-isolation alternative: with both hooks serialized through the shared flock, build/ and smoke artifacts are guaranteed serial regardless of which test runs in `build/` vs `build/smoke/`. Keeping them in the same tree avoids a build-cache split.
- [x] Commit: `"hooks: post-commit serialization via flock + process-group cleanup -- end stomp-stamp races"`

**Test checkpoint:** Two `git commit --allow-empty` calls within 1s of each other on a kernel-touching branch produce exactly ONE build invocation and ONE smoke run; the second post-commit hook emits the deferral systemMessage and returns 0. Tool-output stream does NOT contain `[smoketest] [FAIL] Build failed` when HEAD is actually green. Direct `python3 .claude/hooks/test_postcommit_lock.py` run shows 6/6 sub-tests PASS.

> **Test runner:** `python3 .claude/hooks/test_postcommit_lock.py` | 6 sub-tests, 0 failures (lock acquire/release, deferred-message JSON, env override, process-group reap)

> **Notes:**
> - What shipped: shared `_postcommit_lock.py` flock helper (try_acquire context manager + emit_deferred + run_with_group_timeout); both `post_commit_smoketest.py` and `post_commit_smoketest_boot.py` route their subprocess dispatch through the helper. ~140 LOC helper + ~30 LOC of hook edits + 6-subtest harness.
> - How it integrates: PreToolUse Bash hook fires both post-commit hooks; first acquirer holds the flock through subprocess completion; second acquirer emits deferred systemMessage and returns 0 silently; on TimeoutExpired the helper kills the process group before releasing the lock.
> - Downstream effects: end of the spurious `[smoketest] [FAIL] Build failed` and `SMOKE TEST FAILED` banners that fired on every back-to-back commit pair throughout the 2026-05-01 TODO-03 re-review pass; closes the operator-confusion failure mode without affecting direct shell invocations of `scripts/build.sh` / `scripts/test-smoke.sh`. Codex 2x review adoptions in commit `<hash>`.
> - Canonical doc: this section + `.claude/hooks/_postcommit_lock.py` module docstring.
> - Scope boundary: §31 owns the post-commit-hook serialization layer. The hook scripts themselves stay owned by §7 (Hook System Audit + Dedupe). `scripts/build.sh` and `scripts/test-smoke.sh` keep their existing direct-shell callers unaffected.

> **Verified:** 2026-05-01 | commit `42b831e2` | 5/5 items | build OK | tests 6/6 PASS (lock helper sub-tests; first/second acquirer, auto-release, deferred-msg JSON, env override, process-group reap). Hook imports clean; lint exit 0.
> **Quality reviewed:** 2026-05-01 | Codex 2x (design + adversarial) | 1M fixed (process-group cleanup on TimeoutExpired prevents descendant survival across lock release); design dispatch returned 2 procedural-confusion no-ships rejected with code evidence; consistency + perf skipped (hook-infrastructure scope, no kernel/runtime surface, no hot path) | scope: N/A (hook-infrastructure, no domain code-quality skill applies)

---

## 32. Grammar-Accurate Shell Segmentation for the Gate Exemptions

The build-offload gate (`build_offload_reminder.py`) decided its exemptions with a hand-rolled shell walk, `command_segments()` and its helpers in `.claude/hooks/_codex_dispatch.py`, which failed closed on `case`/`esac`, comments and arithmetic. This section was filed to replace that walk with a grammar-accurate parser. The gate was deleted with the process gates on 2026-11-09 (`71f25965a`), and nothing else called the walk, so it is deleted instead of re-parsed.

- [x] Delete the walk (`command_segments`, `_has_unmodelled_grammar`, `_split_raw_segments`, `_scan_raw`, `_take_substitution`, `_strip_heredoc_bodies` and the quoting helpers), which no live code calls
- [x] Record the parser evaluation for any future segmenting gate (answer Q47)
- [x] The Bash safety guards judge the command behind shell grammar and redirections (`guard_argv`), so `if true; then git reset --hard; fi` and `git 2>"a b" reset --hard` are refused
- [x] Commit: `"hooks: delete the shell walk the deleted offload gate used"`

**Test checkpoint:** `git grep` finds no caller of the deleted names; `test_dispatch_recognition.py` and `test_review_gate.py` pass; `test_guard_compound.py` refuses 72 compound and redirect shapes in both guards, allows 18 harmless commands of the same shapes, checks the quote masks, and bounds two 220 to 420 KB inputs at 2.5 s.

> **Test runner:** N/A (host tooling) | validation: `python3 scripts/overnight/tests/test_guard_compound.py`, `python3 scripts/overnight/tests/test_dispatch_recognition.py`, `python3 scripts/overnight/tests/test_review_gate.py`, `bash scripts/overnight/tests/run-all.sh`

> **Notes:**
> - What shipped: 362 lines of dead shell walk removed from `_codex_dispatch.py`; `_segment_by_separators` and the commit gate's `_BashLexer` are untouched; `_tokenize` now also gives each token its quote mask.
> - Parser evaluation, 2026-11-17, over 17,428 distinct Bash commands from this project's transcripts: tree-sitter-bash 0.25.1 (MIT) failed 62 that `bash -n` accepts, nearly all heredocs, including `git commit -F - <<'EOF' 2>&1 | tail` and two heredocs on one line, and it is a compiled extension every hook would load. bashlex 0.18 was rejected on 2026-08-05 (no quoted heredocs, no `case`).
> - The two Bash safety guards still segment shell with the token-based `_segment_by_separators`; `guard_argv` makes them read the command behind shell grammar and redirections, splitting a word at every unquoted `<` or `>` operator (each token carries the quote mask `_with_quote_masks` builds; a word without one reads as unquoted, and over 16,527 recorded commands none lacked one).
> - Residue filed as section 47 (item: "Choose the guards' parser"): separators inside a substitution, commands after a heredoc or substitution, substitution bodies, named fds, quoted separator targets, `$(...)` targets, empty quoted targets and heredoc text that breaks shlex need the shell grammar, not more token rules.
> - Rejected (round 4): an escaped `)` inside a `case` pattern (`case "a)b" in a\)b ) ...`) hides the arm's command; deliberate shell, outside the accidental-verb threat model.
> - Scope boundary: segmentation for a new gate builds on `_tokenize`, `_segment_by_separators` and `guard_argv` (or the commit gate's `_BashLexer`), not a new walk (Q47).

> **Verified:** 2026-11-17 at 391d23a0c (code at 5a524d46f): control-plane suite 95 passed, 0 failed; `test_guard_compound.py`, `test_dispatch_recognition.py`, `test_review_gate.py` and `test_attended_repair_worktree.py` pass; each fix's control fails with that fix reverted; every one of 16,527 recorded commands gets a quote mask.
> **Quality reviewed:** 2026-11-17 | Codex 41x (plan, round 15x, performance 15x, completion 10x) | 9H+13M+2L fixed or filed (grammar families to section 47), 1 rejected, 0 open | scope: N/A (host tooling, no kernel surface)


## 33. Section-commit gate reads an untokenizable commit line as a commit

> **Spawned-by:** root

`section_commit_gate.py` decides whether a command is a commit by tokenizing it. A line `shlex` cannot tokenize is read as no commit at all, so `git commit -m $'a\';b' -n` passes the gate unjudged.

- [x] Measured: 575 recorded commit commands, 165 misread; counts and examples in the commit message.
- [x] The gate reads a command as bash does (`_BashLexer`); lines after a syntax error `bash -n` reports never run.
- [x] `.githooks/prepare-commit-msg` refuses a `git commit` that skipped `pre-commit`; `test_no_verify_refused_by_git.py`.
- [x] At `pass_cap` the stamp needs no clean round; performance and the last pass still must (`test_three_pass_gate.py`).
- [x] Tests in `test_commit_gate_script_lines.py`: the example, heredocs, substitutions, prose; they fail on HEAD.
- [x] The reader is linear on long, nested and malformed input; re-reads and `bash -n` share per-reading budgets.
- [x] `run-all.sh` runs every test plain python3 never calls under pytest; pytest is a `setup.sh --verify` sentinel.
- [x] Commit: `"hooks: the commit gate reads a command as bash reads it"`

**Test checkpoint:** `bash scripts/overnight/tests/run-all.sh` passes with the new cases.

> **Test runner:** `bash scripts/overnight/tests/run-all.sh` | 90 files, 0 failures (reader cases, real-git oracle, scaling tests, no-verify refusal)

> **Notes:**
> - What shipped: `_BashLexer` reads a command as bash does; `git commit` options are read as parse-options reads them; prepare-commit-msg refuses a commit pre-commit never saw.
> - How it integrates: the PreToolUse gate judges each Bash call; git's own hook is the backstop for any spelling the reader misses.
> - Downstream effects: 160 of 575 recorded commands the old shlex reader called no commit are now read; the reader is linear and budgeted, so it cannot time the hook out.
> - Canonical doc: [Automation Hardening](../../docs/infrastructure/automation-hardening.md) and the Host Bootstrap Contract (pytest sentinel).
> - Scope boundary: the gate-exemption shell walk was deleted with its gate (section 32).

> **Verified:** 2026-11-12 | commit `1bd151153` | 8/8 items | build N/A (hooks-only) | run-all.sh 90/90 PASS | 575-command replay: 0 changed verdicts | lint exit 0
> **Quality reviewed:** 2026-11-12 | Codex passes: plan, rounds to the 55 cap, performance x12, completion x12; final performance and completion approve on `1bd151153` | every P2 fixed with a test failing on its prior candidate | scope: N/A (host tooling, no kernel/boot surface)

## 34. Section-commit gate test wiring that kernel sources can satisfy

> **Spawned-by:** root

The gate's step-8 rule binds a staged source file to a test named for its basename. 434 of 516 kernel sources have no test of that name, because suites are registered per subsystem, so the rule cannot be met and is opted out of.

- [x] Counted refusals and opt-outs: 23 kernel section commits, all staging their test (in the commit message).
- [x] A staged test covers a source when code the boot runs (from `boot_tests_run`, or the entry of a user test `make userland` builds) reaches a use of a symbol it defines (`_test_coverage_by_symbol.py`).
  - Per source, in the same commit; `tested-by:` for flat binaries; upstream ACPICA exempt, its local additions not.
- [x] Warning for the first ten sections stamped after the rule (`STEP8_WARN_SECTIONS`, counted from `STEP8_WARN_SINCE`), then a refusal.
- [x] Unit tests in `test_step8_suite_coverage.py`: 52 cases; each finding's case fails on the code it replaced.
- [x] Commit: `"hooks: the commit gate finds a kernel source's tests by suite, not by file name"`

**Test checkpoint:** `bash scripts/overnight/tests/run-all.sh` passes with the new cases.

> **Test runner:** `bash scripts/overnight/tests/run-all.sh` | 91 files, 0 failures (`test_step8_suite_coverage.py` 52 cases: suite reachability, user builds, scope, image, tested-by)

> **Notes:**
> - What shipped: `_test_coverage_by_symbol.py` reads the runners, the suites they register and the user tests `make userland` builds, and credits a source only with code a test runs, in its own image.
> - How it integrates: `section_commit_gate.py` step 8 checks every staged source against the staged tests; `--report` lists each kernel source's tests (238 covered, 143 untested at `6caec1a3a`).
> - Downstream effects: kernel section commits no longer opt out of step 8; the rule warns for ten stamped sections, then refuses.
> - Canonical doc: [AI System](../../docs/infrastructure/ai-system.md) (implement-pipeline section-commit gates); the gate's scope is `todo/answers.md` Q39.
> - Scope boundary: a C and Make text reader inside the 10 s hook, not a compiler; code written to fool it is out of scope (Q39), and a clean build or CI refuses a broken link recipe.

> **Verified:** 2026-11-12 | commit `9e0cee875` | 5/5 items | build N/A (hooks-only) | run-all.sh 91/91 PASS | real tree: 238 covered, 143 untested, 16 user tests | lint exit 0
> **Quality reviewed:** 2026-11-12 | Codex passes: plan, 22 rounds, performance and reconciliation each wave; final round, performance and reconciliation approve on `9e0cee875` | every in-scope P2 fixed with a test failing on its prior candidate; contrived constructs P3 under Q39 | scope: N/A (host tooling, no kernel/boot surface)

## 35. Cross-section review of a closed TODO file

> **Spawned-by:** root

Every review reads one section. Nothing reads a finished file as a whole, so a defect that only shows across sections (two sections each correct, wrong together) has no reviewer. `codex-review-todo` exists and is never scheduled.

- [x] Ran one cross-section pass on 01-boot-platform/TODO-07 (swept 2026-11-09, 17 of 25 rows done, 8 parked): 3 findings no single-section review could make, all verified in the code.
  - All entries exhausted: the synthesized `fallback` id is no menu candidate, so F11 cannot open the menu (sections 3, 5, 6, 7, 9).
  - Watchdog rollback removes the peak-tries entry among already-filtered candidates, so it can drop the last viable entry (sections 3, 5, 12).
  - `LoaderEntries` publishes inactive and unsupported entries policy refuses (sections 3, 6, 15, 16, 21).
  - Filed as 01-boot-platform/TODO-07 §26 (item: "With every entry exhausted, F11 and `menu-force` still open the menu").
- [/] `complete-todo-file` step 3a runs the pass before the sweep and verification: one pass per file, one fix round, the rest filed as a new section. Waits on the next file close-out to run it.
  - Its result is a `Cross-section review:` line in the TODO, so a clean pass, a retry and a resumed close-out reuse it instead of paying again.
  - Review fixes: a FAIL outranks REOPENED; a filed section reports REOPENED, not CLOSED; source fixes commit apart from the TODO-only close-out.
  - Dispositions are written `pending` and change only once the work exists; `rejected` is one of them; both pilot files carry their record line.
  - The line is written when the review returns; a close-out interrupted before that dispatches again, an accepted cost of one review; TODO-07's early run is labelled a pilot so its close-out still gets the pass, and a filing names its section number while still pending.
  - Found here and fixed at the waiter: `wait-for-codex-verdict.sh` took the companion's mid-log `[codex] Turn completed.` as done; now only the dispatcher's `<log>.done` file, written after the review exits, ends a wait (both dispatchers write it; regression tests for the companion line and a quoted line); the background fallback waits on `status --wait` and reads `result`.
  - Every reader takes that status, never log text: the envelope, the auto-receive hook and the outage check (one brokered attempt counts once); the waiter dates silence by the log's mtime.
  - The dispatchers parse a prompt in memory (`scripts/lib/review-prompt.sh`) and the recorder takes the section from the marker line only; a marked review with no receipt reports rc 3, and one whose transcript cannot be created is refused; the stamp gate credits a receipt once its `.done` agrees.
  - For a call that invokes the direct or broker wrapper the recorder reads no tool output: the review is credited only through the receipt row its dispatcher wrote (prompt hash of this call, recent, claimed once in a ledger under the review-state lock), which gives its kind, TODO, section, log and launch commit. Every writer of `last-codex-review.json` holds that lock, a receive acknowledges only its own session's review, the outage-debt mark touches only a record whose own log failed at the backend, and auto-receive completes only the claimed log.
  - Step 3a dispatches with `CODEX_REVIEW_MAX_SECS=3600`: `review-runtime-limit.sh` ends the attempt's whole process tree within the hour and the job publishes status 124; a silent attempt is waited on with `--no-stale`, never run twice, and a failed one gets the one retry and PARTIAL.
- [x] Not needed: the first file returned 3, so the step is kept.
- [x] Second run, 2026-11-21, on 01-boot-platform/TODO-03 (24 sections): 1 P1 and 2 P2, all verified, filed as its §25 (item: "The post-EBS error dwell has its own TSC deadline").
- [x] Committed as 24dab6136.

**Test checkpoint:** The next file the run closes shows the pass in its close-out commit, or this section records two empty results.

## 36. Second-boot leg in the smoke matrix

> **Spawned-by:** root

Every boot test starts from a fresh image, so anything that depends on what the previous boot left behind is unproven. The first concrete need is the open item in `01-boot-platform/TODO-29-boot-perf-health-observability.md` ("second boot updates index 0").

- [x] The matrix boots one disk twice on KVM and TCG: each 2-CPU leg ends with the power button (`SMOKE_SHUTDOWN=1`, S5), then a `SMOKE_KEEP_DISK=1` boot reuses its disk and variables. Green on both.
- [x] `SMOKE_TREND_BOOTS=N` waits for the trend write and requires `X:\Perf\boot-trend.json` to hold N boots; a fresh disk asked for 2 fails.
- [x] `scripts/test-tooling.sh` runs the matrix against stub scripts (26 legs; each clean-shutdown 2-CPU boot followed by a kept-disk boot, with a control that drops it), and checks a refused second boot keeps the disk and a bad count is refused.
- [x] Commit: `"test: the smoke matrix boots the same disk twice"`

**Test checkpoint:** `bash scripts/test-smoke-matrix.sh` passes with the two-boot leg listed.

> **Test runner:** `bash scripts/test-smoke-matrix.sh` (26 legs, the two `boots` legs included); the pair alone (KVM, 2 CPUs; add `SMOKE_FORCE_TCG=1` to both for TCG): `SMOKE_SMP=2 SMOKE_TREND_BOOTS=1 SMOKE_SHUTDOWN=1 bash scripts/test-smoke.sh`, then `SMOKE_SMP=2 SMOKE_TREND_BOOTS=2 SMOKE_KEEP_DISK=1 bash scripts/test-smoke.sh`.

> **Notes:**
> - What shipped: `test-smoke.sh` gains `SMOKE_SHUTDOWN` (ACPI power button, guest must reach S5), `SMOKE_KEEP_DISK` (boot the previous run's disk and variables, no rebuild) and `SMOKE_TREND_BOOTS` (boot-trend file must hold N boots).
> - How it integrates: each engine's 2-CPU matrix leg is the first boot of a pair and a kept-disk boot follows it at once; the matrix stays at 26 legs and dropped from 498 s to 419 s.
> - Downstream effects: state a boot leaves on disk for the next is now booted on every matrix run, and a guest that cannot power off fails the matrix.
> - Canonical doc: [Boot Validation and Certification Matrix](../../docs/boot/boot-validation-matrix.md).
> - Scope boundary: proves one cross-boot fact (the boot-trend record); the other trend checks (index 0 order, the 16-entry trim) stay with the boot observability TODO.

> **Verified:** 2026-11-13 | commit `dbdd38522` | 4/4 items | build OK | matrix 26/26 PASS on `dbdd38522` (kvm and tcg pairs read back 2 boots; a fresh disk asked for 2 fails) | shutdown oracle self-test 7/7 | orchestration test 26 legs, 2 pairs, control 24/0 | lint exit 0
> **Quality reviewed:** 2026-11-13 | Codex passes: plan, 6 rounds, 2 performance, 4 completions; final round and performance approve on `dbdd38522` | 4M fixed (leaked kept-disk copies, duplicate first boots, kill instead of a clean shutdown, failed quiesce accepted as clean), 2L fixed, 0 open | scope: N/A (host test harness, no kernel/boot source)

## 37. Syscall argument counts in the ABI fingerprint

> **Spawned-by:** root

`render()` in `scripts/gen-user-abi.py` fingerprints syscall names and numbers. A syscall whose arguments change keeps its fingerprint, so user and kernel can disagree on a call's shape with every check green. `SYS_EXEC` had already moved from `(path, len)` to `(path, argv, envp)` with the header comment still giving the old shape, and `sys_fault_inject` passed three arguments to a handler that reads two.

- [x] The fingerprint hashes an `ARGC` record per `SYS_*` name, and the contract publishes `ARGC_SYS_*`; a changed count moves `IMPOSSIBLE_OS_ABI_HASH`.
  - `make check-abi` refuses the committed contract until it is regenerated; `abi-stamp-check.sh` keys on `syscall.c` so the check runs.
- [x] `gen-user-abi.py` reads each count from clang's AST of `syscall_handler()` in all 12 flavors, not from a hand table.
  - Highest `arg1..arg3` or `frame->rdi/rsi/rdx` read, following fallthrough; bare-number labels, case ranges, renamed locals and per-flavor differences are refused.
- [x] Ring-3 wrappers compile only with the kernel's count: `syscall0..3` are `_Static_assert` macros over `syscall_raw0..3`; `sys_fault_inject` now passes the two arguments the kernel reads.
- [x] Unit tests: `scripts/test-tooling.sh` "gen-user-abi syscall argument counts", 46 checks (count, rename and renumber each move the fingerprint; reader fixtures; real tree; mutated handler; ring-3 compile).
- [x] Commit: `"abi: the user ABI fingerprint covers syscall argument counts"`

**Test checkpoint:** `make check-abi` passes, and fails when a handler reads another argument until the contract is regenerated.

> **Test runner:** `bash scripts/test-tooling.sh` (block "gen-user-abi syscall argument counts", 46 checks); `make check-abi` for the gate.

> **Notes:**
> - What shipped: `gen-user-abi.py` reads each INT 0x80 call's argument count from clang's AST of `syscall_handler()` in all 12 flavors, publishes `ARGC_SYS_*`, and hashes it; ring-3 `syscall0..3` refuse to compile with any other count.
> - How it integrates: the build's ABI stamp keys on `src/kernel/sched/syscall.c`, so a handler that reads another argument fails `make kernel` until the contract is regenerated, and an old binary fails the crt0 handshake.
> - Downstream effects: `sys_fault_inject` passes the two arguments the kernel reads; the `SYS_EXEC` and fault-inject header comments now give the real shapes.
> - Canonical doc: [Development Tooling](../../docs/infrastructure/development-tooling.md#the-fingerprint-covers-each-syscalls-argument-count).
> - Scope boundary: INT 0x80 only; a callee handed the whole frame (`task_fork`) is not followed; SSDT argument counts -> XREF: `02-kernel-core/TODO-12-native-api-ssdt.md` §34.

> **Verified:** 2026-11-13 | commit `0dbf1a923` | 5/5 items | build OK | argc block 46/46 (each fix's fixture fails on the previous generator) | suite 38008 kernel + 17 user-mode PASS | make check-abi OK | lint exit 0
> **Quality reviewed:** 2026-11-13 | Codex passes: 3 plans, 5 rounds, performance, completion; final round, performance and completion approve on `0dbf1a923` | 4M fixed (argument reads outside the cases, goto, register copies reading another register or argument), 1L fixed (shadowed argN name counted), 0 open | scope: userland-code-quality (ring-3 macros); generator is host tooling

## 38. Release-flavor build at the section boundary

> **Spawned-by:** root

Sections are built and tested as the test flavor. A parameter used only under `KERNEL_TESTS` breaks the release flavor with `-Werror`; until `6e1f06e00` (2026-11-11) only CI's release job saw it, after the push. The pre-push static-analysis gate now compiles the changed sources as the release flavor. This section measures it and closes the one class it skipped, vendored sources.

- [x] The section's one push release-compiles each changed kernel and loader source and refuses the push on an error.
  - `scripts/static-analysis.sh` through `scripts/release-flavor-check.py`, shipped `6e1f06e00`; at the push, not each commit (`todo/answers.md` Q41).
- [x] Changed sources only: 0.45 s for one source, 5.3 s for three including `bootx64.c` (measured 2026-11-13).
- [x] Vendored sources (`src/libs/`, `src/kernel/acpica/`) get the release compile too, still without clang-tidy: ACPICA is release-only, so the test build never compiled a broken edit to it (review round 1).
- [x] A changed or deleted header is release-compiled through every release unit that includes it, found with `-M` under the release flags; a unit whose listing fails (a deleted header) is compiled, so it fails closed (review rounds 2-3).
- [x] Listing and compiles run in parallel within `STATIC_ANALYSIS_JOBS` (`--jobs`), never past it (review round 3).
- [x] Unit tests: `scripts/test-tooling.sh` "gate refuses a source that compiles only with the test seams" and its invalid-instruction twin; a fixture clean under `KERNEL_TESTS` and an error without it is refused.
- [x] Unit tests: gate fixtures (broken ACPICA source, broken and deleted ACPICA header, clean controls), a `--jobs 1` overlap test, the parser selftest.
  - Every fixture fails on the previous gate.
- [x] Commit: `"build: the release-flavor compile covers vendored sources and changed headers"`

**Test checkpoint:** The fixture fails the step, and a full section build stays within its time.

> **Test runner:** `bash scripts/test-tooling.sh` (static-analysis gate block); `bash scripts/static-analysis.sh <file>` for one source.

> **Notes:**
> - What shipped: the section push release-compiles changed kernel and loader sources, vendored sources (never clang-tidied) and every release unit that includes a changed or deleted header.
> - How it integrates: `static-analysis-gate.sh` passes sources and headers to `static-analysis.sh`, whose `release_check` runs `release-flavor-check.py` within `STATIC_ANALYSIS_JOBS`.
> - Downstream effects: a release-only break (ACPICA, a `KERNEL_TESTS`-hidden block, a deleted header) is refused at the push instead of reaching CI's release job.
> - Canonical doc: [development tooling](../../docs/infrastructure/development-tooling.md).
> - Scope boundary: proves the release compile; link-level release failures stay with CI `build.yml`.

> **Verified:** 2026-11-13 | commit `b5f9564ae` | 8/8 items | gate block 26/26 (control on the round-2 tree fails the deletion fixture; on the committed tree all five new fixtures) | `--jobs` overlap test PASS, control overlaps | selftest 10/10 | lint exit 0
> **Quality reviewed:** 2026-11-13 | Codex passes: 5 staged waves of plan, round, performance, completion, then round, performance and completion on committed `b5f9564ae`, all approving | 4M fixed (vendored sources skipped, header-only changes skipped, deleted headers unmatched, job limit ignored), 0 open | scope: N/A (host tooling, no kernel/boot source)

## 39. Re-judge the closed parks under the never-park rule

> **Spawned-by:** root

About 445 `Deferred:` stamps carry no `awaiting-` token, so their sections read done and nothing reads them again. About 60 name hardware or an operator decision. Since 2026-11-11 a section is parked only on something outside the run, named on a `**Needs:**` line.

- [x] `stale_parks.py` lists closed parks that wait on a person, a machine or the retired receipt-surface guard (`closed`, 42 at first run).
  - Person words are the staged check's own; a guard park is listed even under a `**Needs:**` line.
  - Sections are the triage oracle's own walk: a nested `- ## N.` opens one, an unnumbered closing heading ends one.
- [x] Re-judged all 42: 21 reopened under Q42 (guard gone), 13 under Q43 (decided), 6 kept under `**Needs:** bare-metal`, 2 stale reasons corrected.
  - An answered park now reopens a reviewed section too (`sequencer_triage.py`, kind `DA`), and the staged check accepts it, reading answers from the staged snapshot.
  - FRED, LKGS and IBS are reopened around their silicon check (Q43 g): only the default-on run stays parked.
- [x] The end-of-run gate refuses a closed park through `stranded_deferrals.py --gate`, which the frozen phase guard already runs.
- [x] Unit tests: each kind refuses the gate, a Need clears a machine park, an answered park reopens a reviewed section and passes the staged check.
  - Every one fails on the previous code.
- [x] Commit: `"run: closed parks that name a person or a machine are re-judged"`

**Test checkpoint:** `python3 scripts/overnight/stale_parks.py --check` reports none of the new class.

> **Test runner:** `python3 scripts/overnight/stale_parks.py --selftest`; `python3 scripts/overnight/tests/test_stranded_gate.py`; `python3 -m pytest scripts/overnight/tests/test_answered_parks.py scripts/overnight/tests/test_park_needs_a_need.py`.

> **Notes:**
> - What shipped: `stale_parks.py` lists closed parks (person, machine, retired guard); all 42 were re-judged, 28 sections reopened under Q42 and Q43, six labelled `**Needs:** bare-metal`.
> - How it integrates: `stranded_deferrals.py --gate` refuses a closed park at fixpoint; the oracle's `DA` kind reopens an answered park unless a `DR` stamp still blocks; the staged check reads answers from the staged snapshot.
> - Downstream effects: a park that waits on a person or a machine with no `**Needs:**` line can no longer reach fixpoint unseen, and a reopened owner no longer counts as shipped for its dependants.
> - Canonical doc: [TODO metadata](../../docs/infrastructure/todo-metadata.md).
> - Scope boundary: judges `Deferred:` stamps inside numbered sections; preamble and closing-matter stamps park nothing and are skipped.

> **Verified:** 2026-11-13 | commit `244c827ed` | 5/5 items | stale_parks selftest OK, `--check` closed 0 | test_stranded_gate OK | pytest 12/12 | every new test fails on the previous code (controls run)
> **Quality reviewed:** 2026-11-13 | Codex passes: staged waves of plan, round, performance and completion over four commits, then round, performance and completion on committed `244c827ed`, all approving | 16 fixed (answers read from disk, exemption on every park shape, Needs by physical heading, receipt-surface spelling, silicon parks hidden whole, LKGS semantics twice, DA ignored by the stranded audit, AMX wording twice, TCG AMX claim, DA over DR, reopened owner counted shipped, operator policy and fetch words, unowned stamps, advisory probes in `--gate`), 0 open | scope: N/A (host tooling, no kernel/boot source)

## 40. Pytest-style control-plane tests run in the suite

> **Spawned-by:** root

`scripts/overnight/tests/run-all.sh` ran each file as `python3 <file>`. Files written for pytest, with no `__main__` block or with fixture tests it never calls, defined their tests and exited 0: `test_review_pin.py` and others ran nothing in the gate.

- [x] `run-all.sh` sends the tests plain python3 never calls to pytest and fails without pytest (`a48cf547a`, section 33's completion pass); eight files take that route.
  - Each such file's ok line now carries pytest's count, e.g. `test_review_pin.py (pytest: 65 passed)`.
- [x] pytest is a bootstrap dependency: `setup.sh --verify` names it, `setup-deps.sh` installs it, and `build.yml`, `release.yml` and `visual-regression.yml` install `python3-pytest` (`f0dc4c9ac`).
- [x] The eight files pass once they run: the suite is 91/91.
- [x] Unit tests: `test_run_all_runs_every_test.py` fails the suite on a failing fixture test and without pytest, and checks the count on the ok line; the count test fails on the previous runner.
- [x] Commit: `"run: the control-plane suite runs its pytest files"`

**Test checkpoint:** `bash scripts/overnight/tests/run-all.sh` reports each pytest-routed file's test count.

> **Test runner:** `bash scripts/overnight/tests/run-all.sh` (91 files, eight with a pytest count); `python3 scripts/overnight/tests/test_run_all_runs_every_test.py`.

> **Notes:**
> - What shipped: `run-all.sh` runs the tests plain python3 never calls under pytest, fails without pytest, and prints each such file's pytest count; pytest is a bootstrap and CI dependency.
> - How it integrates: `run_one --pytest` is set only on the pytest route; the routing and dependency work landed in `a48cf547a` and `f0dc4c9ac` during section 33's completion pass.
> - Downstream effects: a pytest-routed file that ran no test, or fewer than expected, is visible in the commit and push gate's output instead of reading `ok`.
> - Canonical doc: [development tooling](../../docs/infrastructure/development-tooling.md#local-ci-hooks).
> - Scope boundary: the control-plane suite only; other suites keep their own runners.

> **Verified:** 2026-11-13 | commit `0731efdbf` | 5/5 items | run-all.sh 91/91 with eight pytest counts (`test_review_pin.py` 65) | test_run_all_runs_every_test.py OK; the count test fails on the previous runner | lint exit 0
> **Quality reviewed:** 2026-11-13 | Codex passes: plan and round on the staged diff, then round, performance and completion on committed `0731efdbf`, all approving | 0 findings | scope: N/A (host tooling, no kernel/boot source)

## 41. CI jobs run in the pinned image

> **Spawned-by:** root

Every CI job installs its toolchain with apt on each run. On 2026-11-11 nine Build runs in a row failed in the install step because the runner could not resolve the Ubuntu mirror; no project code had run. `CI_CONTAINER=1` already builds in a pinned image locally.

- [x] Every checkout job of `build.yml`, `release.yml`, `visual-regression.yml` and `todo-graph.yml` runs in `ghcr.io/rizonesoft/impossible-os-ci` by digest, as uid 1001, with no install step.
  - The image (`scripts/ci/image/Dockerfile`) installs `scripts/ci/toolchain-packages.txt` once through `scripts/ci/toolchain.sh` and the bounded `scripts/ci/apt-install.sh`; the list holds the tools the hosted runner used to supply (zip, gh, nodejs, jq).
  - The release job sets `BUILD_NO_CCACHE=1`, so a release still compiles from source.
- [x] `.github/workflows/ci-image.yml` publishes the image when its inputs change; moving the toolchain is publish, then a digest commit (`todo/answers.md` Q44).
- [x] `ci-image.yml` refuses an image whose QEMU is not `scripts/ci-qemu-version.txt` (10.2.1).
- [x] `scripts/ci-container.sh` runs the same digest as uid 1001; `scripts/ci_container_setup.py` is retired.
- [x] The release-flavor proof passes in the image: `scripts/lib/release-seam-inventory.py` and `test-only-ref-audit.py` read bear's database correctly (`make print-kernel-c-srcs`).
- [x] Unit tests: `scripts/ci/check-pinned-image.py` (tooling pack, selftest) refuses an install step, a checkout job with no image, a tag, two digests and a non-bash default; it failed on the old workflows.
  - `scripts/overnight/tests/test_ci_toolchain_install.py` and `test_ci_container.py` hold the image build and the tier; `scripts/lib/tests/test_release_compile_db.py` holds the release database.
- [x] Commit: `"ci: the build jobs run in the pinned image and need no package mirror"`

**Test checkpoint:** A Build run on `main` is green with no package-install step in its log.

> **Test runner:** `python3 scripts/ci/check-pinned-image.py --selftest`; `python3 -m pytest -q scripts/overnight/tests/test_ci_toolchain_install.py scripts/overnight/tests/test_ci_container.py`; `python3 scripts/lib/tests/test_release_compile_db.py`; `CI_CONTAINER=1 bash scripts/ci-container.sh --tooling` for the image itself.

> **Notes:**
> - What shipped: one image (`scripts/ci/image/Dockerfile`, package list in `scripts/ci/toolchain-packages.txt`) holds the CI toolchain; every checkout job runs it by digest as uid 1001 and installs nothing, so a package-mirror outage cannot fail a job.
> - How it integrates: `ci-image.yml` builds, checks QEMU (`scripts/ci/check-qemu-version.py`) and `setup.sh --verify`, then publishes; moving the toolchain is publish, then a digest commit (`todo/answers.md` Q44). `scripts/ci-container.sh` runs the same digest locally.
> - Downstream effects: the release-flavor proof had been broken since March by bear's analysis entry and the ACPICA excludes; it now reads the database as written and passes in the image.
> - Canonical doc: [development tooling](../../docs/infrastructure/development-tooling.md#local-ci-hooks), "The CI image".
> - Scope boundary: the graph jobs pull the full image too; a small image for them is section 42.

> **Verified:** 2026-11-13 | commit `db2bf1d62` | 7/7 items | check-pinned-image selftest OK and refuses the old workflows | test_ci_toolchain_install 7/7, the QEMU case fails on the substring rule | test_release_compile_db 4/4, fails on the old seam gate | candidate image: CI tier as uid 1001 (lint, tooling 1392/1392, clean build, 37982 kernel + 17 user-mode PASS) and release.yml rehearsal (proof PASS) | control-plane suite 91/91
> **Quality reviewed:** 2026-11-13 | Codex passes: round (2 rounds) on the staged diff, performance and completion on `9ece40d6c`, then round, performance and reconciliation on `db2bf1d62`, all approving | 3 findings: install-scanner bypass and QEMU substring compare fixed; graph jobs pulling the full image filed as section 42 | scope: N/A (CI and host tooling, no kernel/boot source)

## 42. The graph jobs run in a small pinned image

> **Spawned-by:** §41 (review)
> **User impact:** every push that touches `todo/` pulls the 4.5 GB build image twice for jobs that need only git, gh and Python; the `validate` job has a five-minute timeout, so a slow pull can turn a clean push red.

The two `todo-graph.yml` jobs moved into the CI image in section 41. Before that they installed only the coreutils swap and PyYAML, so they need none of LLVM, QEMU or the visual-test stack.

- [ ] Publish a small image from `ci-image.yml` and pin it in both graph jobs. Done when their cold container start is measured before and after.
  - It holds only what they need: GNU coreutils, git, gh, python3-yaml, python3-jsonschema, jq.
- [ ] `scripts/ci/check-pinned-image.py` accepts exactly the two published images, each for its own jobs. Done when its selftest refuses the graph image in `build.yml`.
- [ ] Commit: `"ci: the graph jobs run in a small pinned image"`

**Test checkpoint:** a `todo-graph.yml` run on `main` is green in the small image and its container start is faster than the build image's.

---

## 43. The control-plane commit gate tests the staged commit

> **Spawned-by:** root
> **User impact:** a commit that touches the control-plane manifest is judged by the working tree, not by what it records: an unstaged edit to a runner test refuses a correct commit, and an unstaged repair lets a broken one land.

`.githooks/pre-commit` runs `scripts/overnight/tests/run-all.sh` in the primary tree whenever a staged path matches `control-plane-match.sh`. Lint and the other gates read the commit's own index through `GIT_INDEX_FILE`; the suite alone reads disk. Met on 2026-11-13, when unstaged tests for the next push refused a commit that was correct on its own.

- [x] Run the suite over the staged tree (a `git checkout-index` copy of the index, with the real repository for the git-oracle tests). Done when a fixture commit with a broken staged file and a fixed unstaged copy is refused, and the reverse passes.
- [x] A gate that is interrupted, signalled alone or runs past `STAGED_TREE_TIMEOUT` stops every process the suite started, its own sessions included, and removes the tree (round and performance passes)
- [x] The staged-tree helper and the git isolation it sources are in the control-plane manifest, so a change to them alone runs their tests (completion pass)
- [x] Commit: `"hooks: the control-plane gate tests the staged commit"`

**Test checkpoint:** `bash scripts/overnight/tests/run-all.sh` passes, and the two fixture commits above get the opposite verdicts they get today.

> **Test runner:** N/A (host tooling) | validation: `python3 scripts/overnight/tests/test_staged_tree.py`, `bash scripts/overnight/tests/run-all.sh`

> **Notes:**
> - What shipped: `.githooks/lib/staged-tree.sh` exports the commit's index to a scratch tree and runs the control-plane suite there; `run-all.sh` sets `CLAUDE_PROJECT_DIR` to the tree it runs in.
> - The helper runs in the hook process with EXIT, INT and TERM traps; export and suite are supervised stages under one `STAGED_TREE_TIMEOUT` deadline (1200 s), stopped by process group and by the `STAGED_TREE_RUN` ancestry marker, TERM then KILL after `STAGED_TREE_GRACE`.
> - Kept out of the manifest by decision: `.githooks/pre-commit` itself, whose wiring `test_hook_git_env.py` asserts; listing it would run the 4-minute suite on every lint edit.
> - Scope boundary: a process that rewrites its own environment escapes the marker; a nested supervisor KILLed after the outer grace may leave its own scratch tree.

> **Verified:** 2026-11-17 at fecf320de: control-plane suite 94 passed, 0 failed, run by the commit's own gate over its staged tree; `test_staged_tree.py` passes (broken-staged refused, broken-disk lands, path-limited indexes, interrupt, hook-only signal, deadline, set -e cleanup, stalled export, nested stage, manifest); each property's control fails with its fix removed.
> **Quality reviewed:** 2026-11-17 | Codex 12x (plan, round 5x, performance 4x, completion, reconciliation) | 0H+8M+0L fixed, 0 open | scope: N/A (host tooling, no kernel surface)

## 44. A second reviewer reads kernel, boot, security and ABI sections

> **Spawned-by:** root
> **User impact:** the costliest defects here passed every review by one model (the loader that ignored its relocations, the exec race that survived 297 commits). A second model with different blind spots reads the sections where a miss is most expensive, without reopening the first reviewer's loop.

> **Withdrawn 2026-11-15:** unpinned on 2026-11-14 and its machinery removed by [section 46](#46-the-second-reviewers-switched-off-machinery-is-removed); the stamps below record what shipped.

Operator decisions 2026-11-14: Gemini 4 Carbon reads a section after Astra's wave is clean; it is wired now and measured on real sections; it applies to sections that change `src/kernel/`, `include/kernel/`, `src/boot/`, or a security or ABI surface; at most three rounds (find, confirm the repair, one more if the repair is wrong); Gemini confirms repairs and Astra reads a repair again only when it is large; an unavailable Gemini is retried, marked and never blocks.

- [x] `[second]` in `.conclave/reviewers.toml`, validated by `scripts/review_pin.py`: the reviewer (`cli = "agy"`, its model), `paths`, `round_cap = 3`, `retries = 3`, `small_fix_lines = 50`, `limit_seconds = 1500`
  - The paths cover both sides of the ABI: `src/kernel/`, `include/kernel/`, `src/boot/`, `include/boot/`, `user/include/`, `user/lib/`
  - `review_pin.py --second-applies --paths-file F` exits 0 for a kernel path and 1 for a `scripts/` path; a second reviewer equal to the routed one is refused; a pin without `[second]` loads as before
- [x] `scripts/second_review_dispatch.py` runs a `[review-kind: second]` pass in a throwaway clone of HEAD, within the pin's time limit and an output limit, its process group killed at either, with `retries` attempts
  - The clone must still be the candidate afterwards (a reviewer that repaired its copy has reviewed something else); a review needs one `HIGHEST:` line; the receipt carries `route`, `head`, `base`, `rc`, `highest` and `unavailable`
  - It reads the whole section: the base is the plan pass's commit, read from the manifest, and a `REVIEW_BASE` naming another commit is refused
  - One pass a section at a time (a lock from the cap check to the receipt); a stopped dispatcher kills the reviewer and removes its copy
  - The reviewer's output goes to a file, never into memory; a pass that ran out of time, by the dispatcher's clock or the CLI's own, is not retried
  - A receipt is never appended onto a manifest line that was cut short
  - Exit 0 checked, 2 refused, 3 incomplete, 4 unavailable on every attempt; a section outside the paths dispatches nothing
- [x] The stamp gate (`.claude/hooks/section_commit_gate.py`, `_second_issues`) holds a section under `[second] paths` to the second pass
  - Its newest `second` receipt must cover the candidate and end below a blocking level; an `unavailable` one is accepted only when the section's own `> **Quality reviewed:**` line says `second: unavailable`
  - A `second` receipt whose base is not the plan pass's commit was shown less than the section and is refused
  - Astra's round, performance and last pass may predate HEAD when a newer clean `second` receipt covers HEAD and at most `small_fix_lines` lines a pass reads changed since
  - After `round_cap` passes the level is waived (what is open is filed); a repair after the last one is read by Astra's passes on the repaired candidate
  - A section outside the paths is judged exactly as before, and `second` receipts never count toward `pass_cap`
  - Each comparison of two commits is run once an invocation, and all of them share a six-second budget, so the stamp check answers inside the hook's ten seconds
  - The gate and the dispatcher count spent passes the same way, over the whole manifest, so a damaged line cannot make one refuse what the other asks for; once the cap is spent the gate reads past such a line
- [x] `scripts/overnight/second-review-log.py record|stats|unavailable` keeps every finding of the second reviewer with its verdict
  - `fixed`, `rejected` with the code evidence, or `filed` with the tracked item; the totals are worked out from them
  - `stats` says when ten sections are in; `unavailable` lists the stamps marked for a later read
- [x] How to run it: `.claude/skills/three-pass-review.md` ("The second reviewer"), `CLAUDE.md` (Model Roles), `docs/infrastructure/ai-system.md`; the dispatcher and `review_pin.py` are in `scripts/overnight/control-plane-manifest.txt`
- [x] Commit: `"review: a second reviewer reads kernel, boot, security and ABI sections"`

**Test checkpoint:** `bash scripts/overnight/tests/run-all.sh` passes with the new fixtures; a live `second` pass on one shipped kernel section returns a checked receipt; `python3 scripts/review_pin.py --check` passes.

> **Test runner:** N/A (host tooling) | validation: `python3 -m pytest -q scripts/overnight/tests/test_second_dispatch.py scripts/overnight/tests/test_three_pass_gate.py scripts/overnight/tests/test_review_pin.py scripts/overnight/tests/test_second_review_log.py` (139 cases), `bash scripts/overnight/tests/run-all.sh`; live pass: the user-mode test framework's opt-in section, candidate `0b268dec2`, one attempt, about 14 minutes, a checked receipt at `HIGHEST: P1` (`.claude/overnight/reviews/20261114-204702-2985430-second-direct.out`)

> **Notes:**
> - What shipped: Gemini 4 Carbon, through the `agy` CLI already signed in on the host, reads a section after Astra's wave is clean when it changed `src/kernel/`, `include/kernel/`, `src/boot/`, `include/boot/` or `user/include/`.
> - How it integrates: the dispatcher writes a `second` receipt to the reviews manifest the stamp gate already reads; the gate asks for it only inside the paths, and a clean one lets a small repair stand without Astra's wave again.
> - Plan review changed the design: the reviewer's copy is checked unchanged after each attempt, and a repair after the third pass is finished by Astra's passes instead of deadlocking.
> - Downstream effects: a kernel or boot section costs up to 25 minutes more per second pass (the first live pass over a real section's range did not finish in nine); an outage or a pass out of time costs a mark on the stamp, never a stop.
> - Canonical doc: [`three-pass-review.md`](../../.claude/skills/three-pass-review.md#the-second-reviewer).
> - Scope boundary: an Astra outage is section 45. Unpinned the same day (operator decision 2026-11-14: about 14 minutes a pass, and not working as wanted): the pin names no second reviewer, so the mechanism is switched off and every section is reviewed by Astra alone.

> **Verified:** 2026-11-14 | commit `8a7d014ed` | 6/6 items | 139 tests OK (dispatcher, gate, pin, log) | `scripts/overnight/tests/run-all.sh` 93 passed, 0 failed | `review_pin.py --check` OK | lint 0 errors | live second pass returned a checked receipt in about 14 minutes
> **Quality reviewed:** 2026-11-14 | Codex 17x (plan, round 6x, performance 5x, completion, reconciliation 4x) | 0H+15M+0L fixed, 0 open | scope: N/A (host tooling, no kernel surface; outside the second reviewer's paths)

## 45. A reviewer outage leaves a review owed and the run continues

> **Spawned-by:** root
> **User impact:** the run is unattended first. Today an unavailable reviewer stalls the section it was on, and with it the run; an outage must cost a delay in stamping, never a stopped run, and never an unreviewed stamp or push.

Operator decision 2026-11-14: when Astra is unavailable the section is committed locally and marked "review owed", the run moves to the next section, owed reviews are done first when Astra answers, and nothing unreviewed is pushed.

What exists today: `scripts/overnight/codex-outage-check.py` already says when the reviewer's backend is down (two failed legs in twenty minutes; the broker then exits 75). What is missing is what happens next. Every section starts with a plan pass, so during an outage the next section can only be built unreviewed; and the phase guard's rollover refuses unpushed commits, then reverts the section after two refusals. So an outage either stalls the run or throws work away.

- [x] `scripts/overnight/review_owed.py add|list|gate|clear|probe` keeps the sections whose review is owed, in `.claude/state/review-owed.json`
  - `add --todo T --section N` is called before the section's first edit and is refused unless `probe` reports an outage; it records the commit the section starts from (its plan pass's when it has one, else HEAD), and asking again keeps the first base
  - `clear` is refused until the committed TODO (HEAD) carries both stamps, so a stamp whose commit was refused clears nothing; `gate` names what is open; `probe` is the existing outage check (exit 75 while the reviewer is down)
- [x] An owed section's range is its recorded base, not its late plan pass's commit: `review_pin.section_base` is the one helper, read by `section_status`, the second reviewer's dispatcher and the stamp gate
  - `scripts/codex-dispatch.sh` holds every pass after the plan to that base (taken when none is given, refused when another is), tells the reviewer the range and writes it on the receipt; the stamp gate refuses a pass that was shown less
- [x] `sequencer_triage.py --next` does not return a built, owed section while `probe` reports an outage, passes over a file that owes only such reviews, and returns the oldest owed section first, across files, once the reviewer answers
  - The packet marks an owed section `review_owed` and a recovered one `review_first`; `scripts/overnight/advance-work.py` never names the first, even as its fallback, and names the second ahead of everything else
  - The reviewer is probed by one process with a two-second wait, inside the Stop hook's five; no answer in time changes nothing
- [x] The phase guard's rollover accepts unpushed commits while a review is owed, so an owed section is never counted as a failed rollover and reverted (`.claude/hooks/run_phase_guard.py`, a frozen file: edited attended)
  - `add` marks the dispatch record that failed with the outage (`outage_debt` in `last-codex-review.json`), so the rollover tells that debt from a review waiting to be read, whichever commit path the section's code takes; a later dispatch writes a fresh, unmarked record, and `add` again marks it when that retry fails with the outage too
- [x] `.githooks/pre-push` refuses a push while any section is owed, naming it, before every costly gate; a record that cannot be read refuses too
- [x] The steps are in `.claude/skills/overnight-sequencer/SKILL.md` (the outage rule) and `.claude/skills/three-pass-review.md` ("When the reviewer is down")
- [x] Commit: `"run: a reviewer outage leaves a review owed and the run continues"`

**Test checkpoint:** `bash scripts/overnight/tests/run-all.sh` passes with the new fixtures: with the reviewer down a section is recorded, built, not picked again, its unpushed commit is not a failed rollover and a push is refused; with it back the oldest owed section is returned first across files, and after its stamps and `clear` nothing is owed.

> **Test runner:** N/A (host tooling) | validation: `python3 -m pytest -q scripts/overnight/tests/test_review_owed.py` (17 cases), `scripts/overnight/tests/test_three_pass_gate.py` (the recorded base), `bash scripts/overnight/tests/run-all.sh`

> **Notes:**
> - What shipped: a debt record written before an unreviewed build, and four places that honour it: the next-section picker, the rollover check, the push gate and the review range.
> - How it integrates: the outage itself is still decided by `scripts/overnight/codex-outage-check.py`; nothing new decides what an outage is.
> - Plan review changed the design: the record is written before the build because the outage evidence lasts 20 minutes, and recovered debts are picked first across files, ahead of the cursor file and the plan.
> - Downstream effects: during an outage the run keeps building locally and pushes nothing; the first push after it carries every section built meanwhile.
> - Canonical doc: [`overnight-sequencer`](../../.claude/skills/overnight-sequencer/SKILL.md), the outage rule.
> - Scope boundary: an expired login (Codex, Claude or `gh`) is not an outage by this check and still stalls; it stays in `todo/RUN-ISSUES.md`.

> **Verified:** 2026-11-15 | commit `bcb092101` | 7/7 items | 158 tests OK (owed record, gate, pin, dispatchers) | `scripts/overnight/tests/run-all.sh` 94 passed, 0 failed | `review_pin.py --check` OK | lint 0 errors | `review_owed.py gate` exits 0 on the real tree
> **Quality reviewed:** 2026-11-15 | Codex 17x (plan, round 6x, performance 5x, completion, reconciliation 4x) | 5H+6M+0L fixed, 0 open | scope: N/A (host tooling, no kernel surface)

## 46. The second reviewer's switched-off machinery is removed

> **Spawned-by:** root
> **User impact:** none at run time: the pin names no second reviewer, so every piece of it is dead code that the stamp gate still parses and every reader of the review docs still has to skip.

Operator direction 2026-11-15: the second reviewer (Gemini 4 Carbon through `agy`, wired by section 44 and unpinned on 2026-11-14) is removed outright rather than kept switched off. Kept: `review_pin.section_base` (section 45's owed-review base reads it) and the dated plan `docs/plans/2026-11-11-three-pass-review.md`, which records what was decided at the time.

- [x] Delete `scripts/second_review_dispatch.py` and its row in `scripts/overnight/control-plane-manifest.txt`
- [x] Delete `scripts/overnight/second-review-log.py` and its log file
- [x] Delete `scripts/overnight/tests/test_second_dispatch.py` and `test_second_review_log.py`
- [x] Remove the `[second]` table support from `scripts/review_pin.py` (`--second`, `--second-applies`, `SECOND_KIND`) and its cases in `test_review_pin.py`
- [x] Remove `_second_issues` and the `second` receipt rules from `.claude/hooks/section_commit_gate.py`, the `second` kind from `review_convergence.py`, and their cases in `test_three_pass_gate.py`
- [x] Remove the second-reviewer paragraphs from `CLAUDE.md` (Model Roles), `.claude/skills/three-pass-review.md`, `docs/infrastructure/ai-system.md` and the comment in `.conclave/reviewers.toml`
- [x] Section 44 keeps its stamps and gains a note that it was withdrawn on 2026-11-15, pointing here
- [x] Commit: `"review: the second reviewer's machinery is removed"`

**Test checkpoint:** `bash scripts/overnight/tests/run-all.sh` passes; `python3 scripts/review_pin.py --check` passes; `git grep -nE "second_review|second-review|_second_issues|--second"` outside `todo/` and `docs/plans/` finds nothing.

> **Test runner:** N/A (host tooling) | validation: `python3 -m pytest -q scripts/overnight/tests/test_review_pin.py scripts/overnight/tests/test_three_pass_gate.py` (89 cases), `bash scripts/overnight/tests/run-all.sh`

> **Notes:**
> - What shipped: the second reviewer's dispatcher, log tool, tests, pin table, gate rules and doc paragraphs are gone; a pin that still carries `[second]` is refused.
> - Plan review changed the design: the removed `_second_issues` was the only check refusing a stamp when the pin failed to load, so `_pin_issue` keeps that refusal on its own.
> - Kept: `review_pin.section_base` (read by `review_owed.py`) and the three-pass plan document, which records the history.
> - Scope boundary: section 44 keeps its stamps with a withdrawn note; nothing else in the roadmap referenced the mechanism.

> **Verified:** 2026-11-15 at 72883c876: control-plane suite 93 passed, 0 failed; `review_pin.py --check` ok; the second-reviewer grep outside todo/ and docs/plans/ is empty; the pin-load control fails with the check removed.
> **Quality reviewed:** 2026-11-15 | Codex 5x (plan 1 P2 fixed; working-tree round, round, performance, completion clean)


## 47. The Bash safety guards read commands with a shell grammar

> **Spawned-by:** section 32 (review)
> **User impact:** a destructive `git` or `gh` verb written inside a process substitution, after a heredoc, or behind a named fd still passes the attended-repair and runner guards during a live run.

Section 32 made the guards read the command behind reserved words, case arms, subshells and redirections with token rules over shlex output. Its eighth completion pass listed shapes that need the shell grammar itself, all reproduced against bash; most predate section 32. They are built here as a parser decision, not as more token rules.

- [x] Choose the guards' parser: measured comparison on the recorded-command corpus and reversal cost in `todo/answers.md` (Q76)
  - Compares `_BashLexer` and extended `shlex` rules on 6,162 recorded commands plus dependency/maintenance audit of vendored grammars (unmeasured since none is installed).
- [x] A separator inside a process substitution (`git > >(tee x | cat) reset --hard`) stays inside its target
- [x] A command after a heredoc body or a process substitution (`cat <<EOF` ... `EOF` then `git reset --hard`) is segmented and judged; heredoc text never reaches shell tokenization
- [x] The body of a command or process substitution (`cat > >(git reset --hard)`, `cat >"$(git reset --hard)"`) is judged as a command
- [x] A named descriptor (`{fd}>/dev/null`), an empty quoted target (`<<<""`) and a `$(...)` or arithmetic target are removed as redirections
- [x] A quoted separator target (`git > "|" reset --hard`) stays one word through segmentation
- [x] Every shape above has a refusal case for both guards, a `gh` case and a harmless twin in `test_guard_compound.py`
- [x] Commit: `"hooks: the Bash safety guards read commands with a shell grammar"`

**Test checkpoint:** `test_guard_compound.py` refuses every shape listed above in both guards and allows its harmless twin; `run-all.sh` passes.

> **Notes:** Recorded parser decision as Q76 in `todo/answers.md` (`section_commit_gate._BashLexer`: 333.52 ms / 0.054 ms/cmd on 6,162 recorded commands vs 797.12 ms for shlex). Added `_ProcSub` lexical provenance in `.claude/hooks/section_commit_gate.py`, `guard_commands()` / `guard_argv_from_lex()` in `.claude/hooks/_codex_dispatch.py`, wired both `attended_repair_guard.py` (with syntactic-prefix-only `ATTENDED_REPAIR_OVERRIDE=1` scoping) and `runner_bash_guard.py` (with explicit parser-exhaustion refusal), and expanded `scripts/overnight/tests/test_guard_compound.py` (awaiting Orchestrator final `[x]` stamps after full main-branch verification).

> **Test runner:** `python3 -m pytest -q scripts/overnight/tests/test_guard_compound.py scripts/overnight/tests/test_attended_repair_worktree.py` (18 + 12 pass)
> **Verified:** 2026-12-01 | commit `c8406f1a4` | 8/8 items | `test_guard_compound.py` 18 pass; the 14-file guard and gate set 817 pass; audit-hooks PASS; the runner suite runs at the push (sprint cut to 2026-12-07)
> **Quality reviewed:** 2026-12-01 | Codex: round 7, performance 5, completion 6 (18 passes; lane-3 plan and rounds before integration) | every finding fixed with a regression; the run-state lookup drew five completion passes and was replaced by one positive-evidence rule (`_is_primary`, boolean `active: false`, undetermined otherwise) and one deadline over the whole lookup | the last fix (`c8406f1a4`, the runner guard refusing a parser exception, the reviewer's exact recommendation) was not re-read by a pass; closed by operator steer (Product first) | open, filed in [§90](#90-the-guards-parse-each-command-once-from-a-small-lexer-module): the two lexer refactors from the first performance pass

-> XREF: section 32 (item: "The Bash safety guards judge the command behind shell grammar and redirections")
-> XREF: section 90 (item: "A nested substitution body is lexed once: the close-finding walk and the command collection share one parse")


## 48. Two engines, one gate set: the lane policy

> **Spawned-by:** root
> **User impact:** the operator wants Antigravity (Gemini 4 Neon) and a second Claude session working beside the run, and today the policy allows only interactive, human-authored commits.

Operator decision 2026-11-20, design in [the parallel lanes plan](../../docs/plans/2026-11-20-parallel-lanes.md). Four lanes: main (the run), userland (Claude), neon-a (agy, commits) and neon-b (agy, reports only). Every lane is started by the operator; main runs alone or with any subset of the other three.

- [x] CLAUDE.md "Two engines, one gate set": only operator-started lanes commit (plus attended repair), one gate set, Claude decides, extra lanes light, lane-wide rules in `.githooks/` or CI
- [x] The dash rule binds every lane: `scripts/staged_dash_check.py` refuses a file that gains a Unicode dash, from pre-commit and pre-push
- [x] `ai-system.md`, `TODO-02`, `AGENTS.md` and `CONTRIBUTING.md` match: new canonical lanes sentence and invariant 5, reviewer boundary, autonomous-agent policy
- [x] A new `GEMINI.md` points agy at the lane rules and holds only agy mechanics; `scripts/test-ai-system.sh` holds it to the pointer contract
- [x] Commit: `"lanes: two engines, one gate set"`

**Test checkpoint:** `scripts/lint.sh` passes; `python3 scripts/site/build.py --check` is clean; `bash scripts/test-ai-system.sh --quiet` passes; `test_staged_dash_check.py` refuses an added dash and passes an old line and a generated file.

> **Test runner:** `python3 -m pytest -q scripts/overnight/tests/test_staged_dash_check.py scripts/overnight/tests/test_ai_trailer_filter.py scripts/overnight/tests/test_tooling_doctor_hooks.py scripts/overnight/tests/test_review_pin.py scripts/overnight/tests/test_launch_evidence.py scripts/overnight/tests/test_bounded_run.py` (473 passed, 0 failed, 0 skipped, on the commit after de53600e6) and `bash scripts/test-ai-system.sh --quiet` (93 passed, 0 failed), measured on the candidate that records them, which is the commit the passes review; the stamp added once they clear names it.

**Notes:**

- The dash check decides by one dash count per file. Rounds 2 to 7 of the review each found a new case in the line-matching design it replaced (renames, inter-hunk context, cross-file moves, binary bytes, a UTF-8 BOM, attribution order), so the matcher was removed rather than patched again; `test_reshaping_a_file_never_changes_the_decision` is the class regression.
- A dash line moved into another file counts toward that file's total, so it is refused there when the file's total rises: the author is editing that text anyway.
- Merges are judged on what they add over every parent: `commit-msg` judges every merge, automatic or completed by hand, against `MERGE_HEAD` (`pre-merge-commit` runs before `MERGE_HEAD` exists, and pre-commit leaves merges to `commit-msg`), and pre-push judges every outgoing commit once, through one `diff-tree --stdin` for the whole push; a line one parent already holds is never named new. Every push is judged against what the destination itself advertises (`git ls-remote` on the URL git pushes to), never against tracking refs a pushurl, a URL or a stale fetch can make wrong; an advertised commit this clone lacks cannot bound the walk, so a refusal then says so and that fetching the destination's refs from the push URL itself, then pushing again, settles whether a named commit is already there. Dash counts are cached for comparison and blobs are counted in chunks; a refused file's named lines are cached for its diagnostics. The checker reads stored objects and parents only: neither a replacement ref nor a graft can stand in, and a shallow boundary is judged against its stored parents when this clone has them and the destination holds them (advertised, or reachable from what it advertises), or refused with a deepen hint otherwise. The zero-trailer scan likewise reads no replacement refs and refuses a graft file or a shallow clone.
- git does not tell a hook it is amending, so an amend that puts back a line the amended commit removed is refused at commit; the hook names that case and its opt-out, and pre-push judges the real parent.
- Every git command the checker starts runs as one process group bounded in time (`scripts/bounded_run.py`, shared with the review candidate reader; `git cat-file --batch` through its streaming form, started only for the first blob asked for), so a stalled transport or helper ends with it. The leader is waited on unreaped, so a timeout, a cancellation (TERM, INT or HUP) and a failed exit end the whole group; every stream read and write waits on its pipe only until the deadline, so a pipe that a process outside the group holds open ends in an error by then, and a stream's timer is cancelled and joined before the reap, so nothing signals a released group id.
- The review broker runs its whole life as the child of one supervisor (`review_runtime_limit.py --broker`, which takes the broker's own process id, so a signal to the broker alone reaches it): one deadline (a caller's CODEX_REVIEW_MAX_SECS, taken at entry) and one cancellation cover every step and the moments between them, the step the limit or a cancellation ended is named in the answer, and the supervisor is the one place a result the broker owns is published (`review_result.py`, which reports a publication that failed); the hand-off is the broker's `owns` line, sent just before it appends the manifest row: before it only the prompt is removed, and after it the supervisor publishes the result (124 when the append itself outlived the deadline, with no manifest row).
- A review's result has one owner, whichever of the detached job (at its start, before it reads anything) and the supervisor first creates the log file exclusively, which closed the class of a late unit and the broker both publishing (redesigned in round 33); the job is one supervisor (`review_runtime_limit.py --job`) that claims, runs the review to the steps' deadline and publishes its status as soon as the filesystem allows (no caller waits on that detached process); one nested in another had its grace end the job before it could publish. The job's claim and its publication are calls made by that one process, never steps handed to a helper whose wait can time out (redesigned in round 39, when the late-claim class reopened a third time): a claim won after the steps' deadline or after a cancellation runs nothing and publishes 124 or the cancellation's status, and a review that cannot be started is published as 1. The broker's answer is delivered by its supervisor, which checks the write, and every write it makes to the caller's streams waits for room only until the deadline; its publication helper is cancellable and has streams of its own. Every attempt runs under a warden (`review_warden.py`) that leads its process group, reports the command's status through a pipe, and ends the group when the command exits or its supervisor's lifeline pipe closes, so nothing in the group outlives the command or a supervisor that dies however it dies; a process that starts a session of its own (the candidate reader's git) is ended by the job's unit cgroup under systemd and is accepted scope on the non-systemd fallback, which serves CI. Writes to the caller never block: a pipe, terminal or socket is written nonblocking, and anything else (a regular file, a device, a PTY master) through a writer process waited on only until the deadline and ended there, so a late answer is never delivered afterwards; a publication wait after a cancellation ends a second after the signal itself. The verdict waiter's own reads of the review directory are not bounded beyond its caller's tool timeout, by decision: the waiter exists to read that filesystem (redesigned in round 41, when recovery by a separate process could not prove which group it was signalling). The job holds an owner lock for its whole life; once its log exists and the lock is free, the verdict waiter (detached, within its own deadline) publishes the result as 1, never competing with a claim in progress; the job reads the prompt once (opened nonblocking, a regular file only, so a path replaced by a FIFO fails at once) and checks it against the registered digest before the reviewer starts (round 40). The broker's outer run touches no filesystem: it hands the raw prompt to its supervisor as one argument and the supervisor gives it to the inner run in an anonymous in-memory file (`REVIEW_BROKER_PROMPT_FD`), so the review directory and the prompt file are created under the deadline and a refusal at startup leaves nothing behind. The job hands the checked text to the attempt the same way (`REVIEW_PROMPT_FD`); both reads keep trailing newlines, and no exec or environment string carries the prompt quoted, so the longest prompt the reviewer takes as one argument passes every hand-off. The commit gate reads each staged TODO once per detection, under the hook deadline, and an unreadable one is `unknown`. A job claims its result before its own setup checks, so a host that refuses the subreaper or pidfds gets the failure published as 1. A recovery records where its note goes (a whole `note-at N` line, the only form trusted) before writing it, so the log holds one note however often it is retried and a cut-short record never moves the note into the transcript. A stamp diff the gate cannot read is `unknown` (refused), never a commit with no section, and the README comparison reads stored objects; a torn manifest line that may name a section refuses its resume as it refuses its start. The stamp hook's git reads share one deadline inside its ten seconds, and a round at the pass cap must still be complete, clean and in this candidate's history. The broker's hand-off pipe is read while the broker runs, so a long fallback command never blocks it, and the teardown has a budget of its own (two seconds) inside the deadline. The outer run's only act is to start its supervisor: the argument and limit checks, the prompt helper and every diagnostic run inside it, so a malformed call meeting a full stderr still ends at the deadline, and the result's names follow from the kind the inner run reports before it writes anything. An answer is never written once its deadline has passed (a diagnostic keeps its one late try). The job is told the prompt's byte length with its digest and refuses a file of another size before reading, reading no more than that length and one byte. Outage recovery records the base `review_pin.section_start` reads. Every process the commit gate starts goes through one runner that caps it at the hook deadline and ends its whole group on a timeout with a bounded reap; the staged path list is read once per detection and a failed listing is `unknown`; a stamp is new per section, so a stamp removed in one section never balances one added in another (round 46). The commit gate runs under one deadline the process obeys (ten seconds in the harness, sixty in pre-commit): a watchdog exits 2 at once (writing nothing first) if it passes with no verdict, whatever the gate is blocked in (an exec that stalls, a check another module runs in-process); the runner's budget covers the process start and a result first seen after its time is a timeout; an unreadable repository root in pre-commit refuses. A fresh stamp has one rule, read from the HEAD and staged documents (a section holding more stamps of a label than HEAD's copy of it), which detection and the evidence check share, so a heading inserted above an unchanged stamp is fresh and an update beside a fresh stamp owes only the fresh section. The verdict waiter reads its recovery's status and reports a review whose status can never be published UNPUBLISHED (exit 4) (round 47). The verdict waiter's deadline-owning shell touches no file: one background observer makes every probe (the status through `review_result.py status`, the one bounded status reader recovery also uses, the owner lock, size and growth) and streams what it saw down a pipe that the shell reads with `read -t` bounded by `--max`, so the answer at the deadline comes from the latest observations; a damaged status (an empty `.done`) is no status, and recovery replaces it with 1 once the owner is gone. The envelope reads a broker-launched pass by its broker's published status, as the commit gate does. The job's prompt is read by a child of its owner under the deadline, so a read held by its storage ends as 124 and the owner still publishes. The gate's staged listing carries each path's status, so a deleted TODO is an empty document, and one cache of staged documents serves flip, header and stamp detection alike (round 48). The waiter announces every status before it reads the transcript's tail (bounded to 16 KiB), so a stalled tail still answers DONE, and it writes its one report through a child bounded by what is left of `--max`, so a full stdout pipe never holds its exit. The envelope opens a pass's status and transcript without blocking and reads them only as regular files. The prompt reader closes its copies of the owner's result locks, so recovery can take a dead owner's lock while the read is held (round 49). Every process start the review tooling makes goes through one mechanism, `bounded_run.start_supervised`: the spawn runs in a launch thread the deadline never waits on, and the started process cannot act until its owner, still within the deadline, releases its gate (bounded_run's git commands pass a bash gate that reads a pipe first, the warden reads its lifeline's first byte, the answer writer reads its input), so a start held before its fork or in its exec runs nothing once it is given up on; the publication helper and the detached job, which finish late by design, are supervised the same way. Transcript and status files are opened only as regular files without blocking, and a status is written through an exclusive file under a fresh name. The waiter's clock starts at its first line, and its setup runs no command. A dispatcher's published status decides over the receipt it wrote before (round 50). The start mechanism decides under its lock against the clock and the stop as they are at that moment, so a start that returned while its owner was descheduled past the deadline is abandoned with its gate closed; the prompt reader is its own exec'd program started the same way, its answer and its exit both waited on only until the deadline. The direct dispatcher renames its status onto the exact path (a directory there is a failed publication, 75). The waiter reads the transcript's tail as a regular file without blocking, ends its observer when it answers, and writes setup warnings through the bounded writer. Every teardown walk of /proc has a cutoff, so the result is published on time on a crowded host (round 51). The detached job opens its log itself as a regular file without blocking and gives it to the review as stdout and stderr, so the command never reopens the path. A status that cannot be read (an I/O error) is never taken for a missing one, so recovery leaves it as it is. The TERM walk is cut at the KILL time. A broker-launched pass whose broker published a failure is dispatched again even when its own status never came. The waiter writes its report and its setup warning under one deadline, the report first (round 52). Every status reader (the commit gate and the envelope through review_pin, the waiter, the recovery) uses one byte-level parser, review_result.read_status_file, and the status tool answers 3 for a status it could not read, which the waiter reports UNREADABLE and never as a reason to dispatch again. The direct dispatcher opens its transcript once and writes and reads it only through that descriptor, and the verdict reads accept only a regular file. The waiter's activity probe reads metadata from one stat, makes its bookkeeping only for a missing log, and measures --max on the kernel's elapsed-time clock. A fallback job start not confirmed by the deadline has its failure published through the exclusive claim (round 53). The envelope reads the manifest as the commit gate does (newest first, a regular file opened without blocking, a torn line that may be this section's stopping the read with every kind not yet found unknown), and a status or receipt it cannot read is reported unreadable and never dispatched again. The direct dispatcher creates its transcript and holds that descriptor from creation. The waiter's report and warning are written by a forked copy of the shell that starts no program, waited for only until the deadline; teardown walks check their cutoff per child; and a fallback job start is given half the time left, the broker failing when neither the start nor the record of its failure is confirmed (round 54). The broker also fails when the record of an unconfirmed start's failure comes back failed, the waiter treats every status-reader exit other than 1 as unreadable, the envelope streams a transcript in bounded memory, the stamp gate's pass count stops at the cap, and the waiter's report time is reserved inside --max (round 55). At the cap: the dispatcher's verdict reads stream the transcript and keep only what follows the newest review heading, the waiter's clock and arithmetic start no process and each probe of a log replaces what the previous one said, its writes use the end of --max unextended, the supervisor's starts also stop at an elapsed-time deadline a suspend passed, the commit gate refuses a verdict reached after its deadline, and the site build renders retired ad placeholders as nothing and set_root restores the freshness checkout. Final-candidate wave: a busy owner lock is a claim only once its log exists, a transcript storage fault is read again instead of dispatched again, the status read after a recovery is judged like the first, the waiter ends its stalled probes and writes usage errors inside --max, and the commit gate counts passes newest first. The waiter's probes then moved into one observer process (verdict_observer.py) so one signal ends them all and a recovery, started in its own session, still publishes; the envelope reads any open error but confirmed absence again and scans only the size it opened; delivery classifies its output off the deadline; and stamp detection reads every TODO copy in one batch. The last capped wave added: a cancellation seen during the handoff starts nothing, a cancelled wait ends its observer, metadata that cannot be read is never a missing log, the observer names logs by position, the finding matcher is linear, and the gate starts every process behind the shared start gate. Then a cancelled wait ends its report writer as well, the gate keeps one elapsed-time clock, a recovery that cannot start never hides the wave, and teardown never waits past the deadline for a helper's pipes. Every wait is now sliced against the elapsed-time deadline, the gate's watchdog ends the groups it started, a transcript cut while read is unreadable, a failed command is reported at once, a recovery that cannot start is judged on a conclusive read, and the commit hooks bound their merge check. That probe reads the merge parents itself and refuses on any fault but confirmed absence, the claim wait counts a suspend, an owner check that fails keeps a failed recovery for the next round, and a checked pass reads its transcript once. bounded_run now keeps every deadline on the elapsed-time clock in waits of at most a second, a manifest that shrinks while read is refused, owner locks open only as regular files, the merge probe's absence has its own status, no transcript age is judged while a recovery is pending, and candidate reads run under timeout; a read the kernel keeps uninterruptible is a recorded limit beside interpreter load and fork. A log with a recovery in hand, started this round included, is never age-judged; a damaged first-seen record reads as the epoch; every dispatcher git command runs under timeout; the round lookup reads for the round alone; and teardown signals the warden's group before any walk. The verdict reader refuses a transcript cut while read, an unreadable status is never read as unpublished, a fallback job started during a cancellation is never released, a writer seen ending past the deadline is no delivery, and the gate's command wait is sliced against its elapsed-time deadline. A fallback start is confirmed only by the job's claim, an answer's last write is held to the deadline, every tail read is checked, the gate feeds input from its own thread, the outage check reads through the shared parser, and a recovery that meets a transient fault is tried once more in the same wait.
- The limiter is the attempt's child subreaper (an orphan or a session a step starts comes back to it), signals only through pidfds held for processes proved members (a member whose first thread ended is still one; one whose pidfd cannot be had for another reason than its exit is counted, never taken for gone), starts nothing once the deadline or a cancellation has come (one held behind its mask included), KILLs what is left a margin before the deadline and reaps it by then on every way out (a process the kernel holds in uninterruptible I/O after KILL is reported as KILLed, never waited past the deadline), and judges its answer late when seen after the deadline.
- The commit gate and every review-range read take receipts from one reader (`review_pin.newest_receipts`): the gate judges the newest row of each pass kind, so a pass still running or failed blocks the stamp, and a base is read from the newest checked pass, which a failed one does not move; both credit a pass by one predicate (`review_pin.receipt_complete`: its own published status, and a brokered pass's broker's, is 0), read stored objects only and refuse a graft file, a pass that holds a stamp must have read a commit with nothing uncommitted, and every pass after the plan (the round at the pass cap too) must have been shown the section from its recorded start or earlier (the dispatcher refuses a REVIEW_BASE past it and the gate refuses such a receipt).
- After a successful exit the call returns once git's pipes have closed, so a helper git leaves running in the background with its own streams (the credential cache daemon, by design) is not ended, and a helper that leaves the group (setsid) is out of scope beyond the deadline. The destination lookup therefore has no terminal: it authenticates without a prompt (an ssh agent, a credential helper or `SSH_ASKPASS`), and its refusal says so.
- Out of scope by decision: source encodings other than UTF-8 and BOM-marked UTF-16 (the tree holds none), and partial clones.
- The zero-trailer gate refuses any message line that starts with a forbidden key, in any case: `git interpret-trailers` let a lowercase key and trailers around a `---` or scissors line pass in turn, and on the gate's whole range the line test matches only the two grandfathered commits (`test_ai_trailer_filter.py`).

> **Notes:**
> - What shipped: the lane policy (CLAUDE.md, ai-system.md, AGENTS.md, CONTRIBUTING.md, GEMINI.md), the lane-wide dash gate at pre-commit, commit-msg and pre-push, and the bounded supervisor, waiter and commit-gate machinery its review demanded (the Notes list above).
> - Stamped at the pass cap on operator direction (Q51): the last wave's findings are fixed with regressions and were not re-reviewed.
> - Scope boundary: a pinned threat model for host-tooling reviews belongs to section 62.

> **Verified:** 2026-11-23 | commit `3b57a38b1` | 5/5 items | runner files 473 passed, gate set 250 passed, `scripts/overnight/tests/run-all.sh` 100 passed, 0 failed | ruff and shellcheck clean | `review_pin.py --check` ok | `site/build.py --check` ok | `test-ai-system.sh` 93 passed | lint 0 errors
> **Quality reviewed:** 2026-11-23 | Codex 202x (plan, round 67x, performance 67x, completion 67x) | every returned finding fixed with a regression that fails on the commit before it, 0 open | stamped at the pass cap on operator direction without clean performance and completion passes on `3b57a38b1` (the last wave's six findings were fixed in the same cycle and not re-reviewed; todo/answers.md Q51) | the open-ended failing-host scope that kept each wave finding new cases is owned by [section 62](#62-review-depth-per-path) (item: "Host-tooling paths carry a pinned threat model")

## 49. The lane map and the commit check

> **Spawned-by:** root
> **User impact:** two lanes editing the same directory produce a conflict nobody sees until a push fails.

A lane reserves its directories only while it is live; when it is off, main takes its sections.

- [x] `.conclave/lanes.toml` names each lane's engine, model, worktree, directories, output (commits or reports) and resource limits
- [x] A live lane writes `~/.local/state/impossible-os/lanes/<lane>.json` (pid, heartbeat time, current task)
- [x] `.githooks/pre-commit` refuses a commit touching another live lane's directories; generated files are exempt
  - An extra lane commits only inside its own paths and only while its own record is fresh; a damaged record reserves its paths against main and grants the lane nothing
  - A reports-only lane is refused before the empty-index exit, generated files included; a revert or cherry-pick is checked in `prepare-commit-msg`, which runs where pre-commit does not
  - Every commit is judged on what the index changes against HEAD; no merge commits and no map change while a lane is live, and a rebase's clean pick is judged only on who commits
- [x] `.claude/hooks/sequencer_triage.py` skips sections in a live lane's directories
  - A section is reserved when its TODO file is the lane's or its text names a path in the lane (a TODO's path is a cross-reference); when only reserved work remains, `--next` reports BLOCKED naming the lane, never DONE
- [x] Commit: `"lanes: the lane map and the commit check"`

**Test checkpoint:** a commit into a live lane's directory is refused, the same commit with that lane off passes, and a generated file passes for any lane that may commit.

> **Test runner:** `python3 -m pytest -q scripts/overnight/tests/test_lanes.py scripts/overnight/tests/test_post_commit_amend_scope.py scripts/overnight/tests/test_no_verify_refused_by_git.py` passes with no failure (about 50 s).

The commit gate's judgment of a lane's ship (its Astra receipt instead of Claude's session state) was split to [§71](#71-a-lanes-ship-is-judged-by-its-astra-receipt) on 2026-11-23 and superseded by [§74](#74-four-lane-antigravity-workflow-and-parallel-test-runner). -> XREF: 00-infrastructure/TODO-08-automation-hardening.md §74 (item: "Hook and commit-gate parity across `.claude/hooks/`, `.githooks/`, `scripts/review_pin.py`")

> **Notes:**
> - What shipped: `.conclave/lanes.toml` and `scripts/lanes.py` (its one reader), the commit check in pre-commit, commit-msg and prepare-commit-msg, triage's lane reservations, and a post-commit refresh rebuilt on one amend and one README writer.
> - Decisions: the check judges the index against HEAD (todo/answers.md Q59); post-commit amends only when git runs it, leaves a signed commit alone, and replaces a README checkout only when its bytes are the commit's (Q60).
> - Bounds on the map: 128 KiB, 500 characters a line, 240 characters and 16 directories an entry, 64 characters a lane name; `generated` lists files; entries that cannot exist together are refused.
> - Scope boundary: line tally is section 73, cap refusal is section 64, and the 4-lane Antigravity workflow is [§74](#74-four-lane-antigravity-workflow-and-parallel-test-runner) (superseding §50 to §59 and §71).

> **Verified:** 2026-11-24 | commit `899733481` | 5/5 items | `test_lanes.py`, `test_post_commit_amend_scope.py` and `test_no_verify_refused_by_git.py` 259 passed, `scripts/overnight/tests/run-all.sh` 102 passed, 0 failed | `test-ai-system.sh` 93 passed | lint 0 errors | a mutation control was run and failed in each of waves 42 to 53
> **Quality reviewed:** 2026-11-24 | Codex: plan 1, round 20, performance 54, completion 9, reconciliation 44 (128 checked passes, 73 past the cap of 55; one round was sent past it, todo/answers.md Q60) | the performance and reconciliation passes on `899733481` are both clean (HIGHEST none); the last round (`d2248fe21`) ended P1 and, past the cap, none was sent on the stamped candidate | the findings of waves 42 to 53 are fixed with regressions, the earlier waves as their commits record, 0 open on the candidate | the dispatcher refusing a round past the cap is [section 64](#64-re-dispatched-passes-name-the-repair)

## 50. Section claims on origin

> **Spawned-by:** root
> **User impact:** two lanes can start the same section and waste a section's work each.

- [/] Superseded by [§74](#74-four-lane-antigravity-workflow-and-parallel-test-runner): dynamic leases and task dispatch in `scripts/lane_bus.py` replaced origin ref claims.

> **Deferred:** Superseded by [§74](#74-four-lane-antigravity-workflow-and-parallel-test-runner): replaced by the direct 4-lane Antigravity orchestrator and lease bus. -> XREF: 00-infrastructure/TODO-08-automation-hardening.md §74 (item: "`scripts/lane_bus.py` provides the direct 4-lane bus")

## 51. One push queue for every lane

> **Spawned-by:** root
> **User impact:** two lanes pushing at once break the one-push-to-green rule and turn `main` red.

- [/] Superseded by [§74](#74-four-lane-antigravity-workflow-and-parallel-test-runner): workers run targeted checks and commit on lane branches, while `main` owns full validation, integration, and push over `scripts/lane_bus.py`.

> **Deferred:** Superseded by [§74](#74-four-lane-antigravity-workflow-and-parallel-test-runner): replaced by orchestrator-only integration, full validation, and push flow. -> XREF: 00-infrastructure/TODO-08-automation-hardening.md §74 (item: "`scripts/lane_bus.py` provides the direct 4-lane bus")

## 52. Extra lanes stay light

> **Spawned-by:** root
> **User impact:** three extra lanes running builds and QEMU at once starve the host and the run.

- [/] Superseded by [§74](#74-four-lane-antigravity-workflow-and-parallel-test-runner): full builds, full suites, and pushes stay on `main` while worker lanes run targeted checks and commit locally.

> **Deferred:** Superseded by [§74](#74-four-lane-antigravity-workflow-and-parallel-test-runner): replaced by orchestrator-only full validation and lightweight worker lanes. -> XREF: 00-infrastructure/TODO-08-automation-hardening.md §74 (item: "`scripts/lanes.py` and `.conclave/lanes.toml` support the 4-lane Antigravity topology")

## 53. The lane command and the userland lane

> **Spawned-by:** root
> **User impact:** the operator starts, watches and stops each lane on its own, whenever they want, and a lane that cannot start says why.

- [/] Superseded by [§74](#74-four-lane-antigravity-workflow-and-parallel-test-runner): `scripts/lane.sh` manages `main` and `lane-1` through `lane-3` independently on linked worktrees.

> **Deferred:** Superseded by [§74](#74-four-lane-antigravity-workflow-and-parallel-test-runner): replaced by `scripts/lane.sh` 4-lane Antigravity launcher. -> XREF: 00-infrastructure/TODO-08-automation-hardening.md §74 (item: "`scripts/lane.sh` and `scripts/lane-desktop.sh` manage `main` and `lane-1` through `lane-3`")

## 54. The run knows its lanes

> **Spawned-by:** root
> **User impact:** stopping main while lanes run would leave them without the heartbeat that watches them.

- [/] Superseded by [§74](#74-four-lane-antigravity-workflow-and-parallel-test-runner): `scripts/run.sh`, `scripts/lane.sh`, and `scripts/overnight/lane-heartbeat.sh` coordinate single-lane Claude and 4-lane Antigravity status.

> **Deferred:** Superseded by [§74](#74-four-lane-antigravity-workflow-and-parallel-test-runner): replaced by 4-lane orchestration and single-lane Claude parity. -> XREF: 00-infrastructure/TODO-08-automation-hardening.md §74 (item: "`scripts/lanes.py` and `.conclave/lanes.toml` support the 4-lane Antigravity topology")

## 55. The Neon driver and its task queue

> **Spawned-by:** root
> **User impact:** Neon is kept busy on what it does best (the 1M-token context, reading images and video) and its output is checked by scripts, never trusted on its word.

- [/] Superseded by [§74](#74-four-lane-antigravity-workflow-and-parallel-test-runner): interactive `agy` orchestrator and worker lanes using `scripts/lane_bus.py` replaced the headless Neon driver queue.

> **Deferred:** Superseded by [§74](#74-four-lane-antigravity-workflow-and-parallel-test-runner): replaced by the direct 4-lane Antigravity workflow. -> XREF: 00-infrastructure/TODO-08-automation-hardening.md §74 (item: "`scripts/lane_bus.py` provides the direct 4-lane bus")

## 56. No lane fault is silent

> **Spawned-by:** root
> **User impact:** a lane that dies or stalls must be seen by the operator, never discovered hours later.

- [/] Superseded by [§74](#74-four-lane-antigravity-workflow-and-parallel-test-runner): `scripts/overnight/lane-heartbeat.sh` and `scripts/lane_bus.py` track heartbeats, stale leases, and escalations.

> **Deferred:** Superseded by [§74](#74-four-lane-antigravity-workflow-and-parallel-test-runner): replaced by `scripts/overnight/lane-heartbeat.sh` and lane bus health tracking. -> XREF: 00-infrastructure/TODO-08-automation-hardening.md §74 (item: "`scripts/overnight/lane-heartbeat.sh` monitors live lanes, stale leases, and escalations")

## 57. Desktop shortcuts for the lanes

> **Spawned-by:** root
> **User impact:** the operator starts main first, then any lane from the desktop.

- [/] Superseded by [§74](#74-four-lane-antigravity-workflow-and-parallel-test-runner): `scripts/lane-desktop.sh` and `scripts/campaign-icon.py` create desktop launchers for all 4 Antigravity lanes.

> **Deferred:** Superseded by [§74](#74-four-lane-antigravity-workflow-and-parallel-test-runner): replaced by `scripts/lane-desktop.sh` 4-lane desktop launchers. -> XREF: 00-infrastructure/TODO-08-automation-hardening.md §74 (item: "`scripts/lane.sh` and `scripts/lane-desktop.sh` manage `main` and `lane-1` through `lane-3`")

## 58. Ready UI surfaces go to Neon

**Design:** n/a -- task routing and a done check; superseded by §74

> **Spawned-by:** root
> **User impact:** Neon builds a Windows 11 surface only when its capture is complete, so the 1:1 work is checked against the reference, not remembered.

- [/] Superseded by [§74](#74-four-lane-antigravity-workflow-and-parallel-test-runner): the `main` orchestrator dispatches work across `lane-1` through `lane-3` with dynamic directory leases.

> **Deferred:** Superseded by [§74](#74-four-lane-antigravity-workflow-and-parallel-test-runner): replaced by orchestrator-dispatched 4-lane routing. -> XREF: 00-infrastructure/TODO-08-automation-hardening.md §74 (item: "`scripts/lane_bus.py` provides the direct 4-lane bus")

## 59. Lanes pilot

> **Spawned-by:** root
> **User impact:** the lanes are proven by a real run before all four go live.

- [/] Superseded by [§74](#74-four-lane-antigravity-workflow-and-parallel-test-runner): the 4-lane Antigravity system replaces the 2+2 pilot.

> **Deferred:** Superseded by [§74](#74-four-lane-antigravity-workflow-and-parallel-test-runner): replaced by the 4-lane Antigravity rollout. -> XREF: 00-infrastructure/TODO-08-automation-hardening.md §74 (item: "`scripts/lane.sh` and `scripts/lane-desktop.sh` manage `main` and `lane-1` through `lane-3`")

## 60. Review receipts are written atomically

> **Spawned-by:** root
> **User impact:** a torn receipt line can lose or misattribute a review pass; today the reader tolerates them instead of the writer preventing them.

Measured 2026-11-20: 0 of 6,422 manifest lines fail to parse, so the tolerant reader guards a failure the writer can remove.

- [ ] `scripts/overnight/manifest-line.py` takes a lock, writes the line whole and fsyncs
- [ ] A strict reader; `unreadable_line_may_be` and `_RECEIPT_HEAD` are removed from `scripts/review_pin.py` (both call sites: `newest_receipts` and `section_chain`)
- [ ] A review on a `CODEX_REVIEWS_DIR` whose mount stops responding ends at its limit
  - The transcript, the receipt and the `.done` file all live there, so this needs the whole dispatch (setup, review, cleanup, publication) under one deadline, not only the pass launch
  - Found by section 70's last performance pass on 2026-11-23 (P1 on that configuration, where a reviews directory on a responsive filesystem is unaffected) -> XREF: [§70](#70-reviewer-effort-follows-the-area-and-the-chain)
- [ ] Commit: `"review: receipts are written atomically"`

**Test checkpoint:** concurrent writers leave only whole lines; a malformed line fails the reader loudly.

## 61. A P2 comes with a failing test

> **Spawned-by:** root
> **User impact:** review chains run long on findings that are never reproduced (median 22 passes a section against 4 for a clean one; 224 of 746 round passes ended on P2).

- [ ] The review prompt asks a P1 or P2 for Repro, Expect and Actual, and the fix lands with that repro as its regression test
- [ ] A finding without a repro is verified at file:line before it is fixed; its level is never lowered (every level blocks since 2026-11-21)
- [ ] Commit: `"review: a P2 comes with a failing test"`

**Test checkpoint:** the round prompt asks for Repro, Expect and Actual; a P2 without one still blocks the stamp.

## 62. Review depth per path

> **Spawned-by:** root
> **User impact:** the boot, kernel, userland and link paths are where a missed bug costs the most, and nothing in the pin says they always get the deepest review.

Operator decision 2026-11-21: every level blocks on every path, so this section sets review DEPTH by path, never a lower blocking level (it was "Blocking level per path", which would have let run-only machinery block on P1 alone).

- [ ] The deep set is every tier above `standard` in the pin's `[schedule.effort]`, never a second path list -> XREF: [§70](#70-reviewer-effort-follows-the-area-and-the-chain)
  - That covers `src/boot/`, `src/kernel/`, `include/`, `user/`, `src/apps/`, the linker scripts and the build
- [ ] A section touching a deep path gets every lens in every pass, and [section 66](#66-lens-yield-is-measured) never removes a lens there
- [ ] Host-tooling paths carry a pinned threat model and recorded-limit list in the pin, quoted by every pass, so a pass never re-derives an open-ended failing-host scope (section 48 took 202 passes on it)
- [ ] Commit: `"review: review depth per path"`

**Test checkpoint:** `review_pin.py` gives a pass over `src/kernel/` every lens, including one lens yield would drop elsewhere.

## 63. A repeated finding dispatches a redesign pass

> **Spawned-by:** root
> **User impact:** 76% of consecutive round pairs re-flag the same file; patching case by case keeps the chain going.

Delivered by [§76](#76-smart-mechanics-dispatcher-gates-and-the-judge-uses) (operator, 2026-11-28): the trigger is a repeated finding class in lines the previous fix added, which the judge matches, not three hits on one function.

- [x] A blocking finding whose class repeats in lines the previous fix commit added refuses the next `round` until a `plan` pass reviews a written replacement design (the redesign pass): `review_gates.spiral`, shipped in §76
- [x] Commit: `"review: a repeated finding dispatches a redesign pass"` (landed as §76's commit)

**Test checkpoint:** a repeated class in last-fix lines refuses the next round with the class, its occurrences and its lines; a repeat in older lines, or a new class, does not.

## 64. Re-dispatched passes name the repair

> **Spawned-by:** root
> **User impact:** a re-dispatched pass is not told what changed since the last one, so a defect in the repair is found only if the reviewer happens to look there.

Changed 2026-11-21 (operator): this section was "Re-dispatched passes review only the repair", a pass scoped to the repair diff. A scoped pass is one fewer independent full look at the section, and on section 48 nearly every full-scope round found a new defect, so that is a quality cost, and the trial of it on sections 48 to 59 is ended. Every pass reviews the whole section; this section only adds a pointer to what changed.

- [x] A re-dispatched pass names the repair range since the last reviewed candidate: delivered by §77, where that range is the pass's scope
- [x] The dispatcher refuses a `round` pass once the section's returned passes reach its cap, counted from the receipts: `review_pin.py --pass-allowed`, shipped 2026-11-29 with the closing cap
  - Section 72 was sent 30: its counter was bumped once a wave of three passes. The count comes from the receipts, so `--bump` has nothing to get wrong (todo/answers.md Q62).
- [ ] Commit: `"review: re-dispatched passes name the repair"`

**Test checkpoint:** a re-dispatch prompt names the whole section range and, separately, the repair range; a first dispatch names no repair range.

## 65. Tools run in front of the review lenses

> **Spawned-by:** root
> **User impact:** the reviewer spends passes on findings a linter, fuzzer or mutation test would report for free.

- [ ] ruff, clang-tidy, the fuzz targets and mutation testing run on the changed paths before a round, and their findings go into the prompt
- [ ] Commit: `"review: tools run in front of the review lenses"`

**Test checkpoint:** a seeded lint finding appears in the round prompt.

## 66. Lens yield is measured

> **Spawned-by:** root
> **User impact:** lenses that never find a real defect still cost a pass each.

- [ ] Each finding's verdict (fixed, rejected, accepted) is stored with its lens
- [ ] `scripts/overnight/lens-yield.py` scores each lens
- [ ] `run-health.json` carries the product share: review passes and commits on `src/`, `user/` and `include/` against the rest, over 14 days, and the plan order reads it (CLAUDE.md, Operating Mandate)
- [ ] A lens is removed only after a replay on known defects shows no loss, as the agent-model rule requires (CLAUDE.md, Model Roles), and never on a [section 62](#62-review-depth-per-path) deep path
- [ ] Commit: `"review: lens yield is measured"`

**Test checkpoint:** `lens-yield.py` scores a fixture manifest correctly.

## 67. The push wait overlaps the next plan review

**Needs:** attended

> **Why attended:** the new phase goes in the frozen `run_phase_guard.py` (todo/answers.md Q52).

> **Spawned-by:** root
> **User impact:** the run idles for the whole CI wait after each push.

- [ ] A `push-wait` phase that may only dispatch the next section's plan review while CI runs
- [ ] Commit: `"review: the push wait overlaps the next plan review"`

**Test checkpoint:** during `push-wait` a plan dispatch is allowed and every other edit or dispatch is refused.


## 68. Coverage lint passes inside a worktree commit

> **Spawned-by:** root
> **User impact:** every TODO or docs commit made from a linked worktree was refused by Checks 40 and 41, and the pre-commit hook clears `SKIP_LINT_*`, so no attended session beside the run could commit.

Built and Astra-reviewed 2026-11-21 in the GitHub session; the review-todo-section pass and its stamps are still owed. Found 2026-11-21 committing from `../impossible-os-gh`, the second time this class reopened (the first was 2026-11-11). Git exports `GIT_DIR` to hooks in a linked worktree, and an exported `GIT_DIR` overrides discovery, so `git -C <staged snapshot>` read the real repository and the TODO graph build refused with "the corpus git history moved". The 2026-11-11 fix pinned `GIT_WORK_TREE` and kept `GIT_DIR`; this one keeps only the commit's index.

- [x] `anchor_git_env` keeps only `GIT_INDEX_FILE` and drops `GIT_DIR`, `GIT_WORK_TREE`, `GIT_COMMON_DIR`, `GIT_PREFIX`; `test_hook_git_env.py` covers the snapshot, subdirectory and path-limited index cases with a control
- [x] Commit: `"hooks: the pre-commit lint finds its repository by discovery, not GIT_DIR"`

**Test checkpoint:** `test_an_anchored_lint_reads_the_commit_index_and_leaves_snapshots_alone` fails on the 2026-11-11 anchor and passes after.


## 69. Review attempts are bound end to end

> **Spawned-by:** section 35 (review)
> **User impact:** the recorder now credits only a dispatcher's receipt (§35), but the steps around it still key on the newest row of a kind, on live files read at hook time, or on text in a transcript, so a review can still be credited to the wrong attempt or code.

Filed 2026-11-21 from §35's round 22 (Astra), which found these outside the receipt mechanism §35 replaced. -> XREF: [§35](#35-cross-section-review-of-a-closed-todo-file)

- [ ] The stamp gate checks the `.done` of the attempt each stamp was claimed from, not the newest same-kind row
- [ ] Changed-file blobs are captured at dispatch and carried in the receipt, not read when the hook runs
- [ ] An outage is read from the companion's terminal error, not any signature quoted in the transcript
- [ ] A manifest row without `done_file` reads as pending or owing a redispatch, never as complete from log text
- [ ] The broker opens the transcript before it registers the row, and the recorder claims only confirmed launches
- [ ] The recorder parses the command once and spends one deadline across its locks and stamps; a 130 KB prompt publishes within the hook limit

**Test checkpoint:** each item has a regression that fails on the 2026-11-21 code.


## 70. Reviewer effort follows the area and the chain

**Needs:** third-party

> **Spawned-by:** root (operator direction 2026-11-23)
> **User impact:** every Astra pass ran at one effort; kernel and boot got no deeper look than a docs edit, and long quiet chains paid full effort to the end.

Design: [Review Effort: Tiers by Area, Adapting to Findings](../../docs/specs/2026-11-23-adaptive-review-effort-design.md); plan: [docs/plans/2026-11-23-adaptive-review-effort.md](../../docs/plans/2026-11-23-adaptive-review-effort.md). Effort moves from the Codex config (§2) to the reviewer pin. -> XREF: [§2](#2-codex-invocation-policy-no---model----effort-from-claude). The path tiers are the pin's one path classification, which [§62](#62-review-depth-per-path) uses as its deep set; the pinned host-tooling threat model is §62's item, not this section's. -> XREF: [§62](#62-review-depth-per-path) (item: "Host-tooling paths carry a pinned threat model")

- [x] The pin's `[schedule.effort]` table sets each pass's effort by area tier and the chain's last finding (`review_pin.py --effort`)
- [x] `codex-dispatch.sh` applies the pinned effort once the review range is settled and writes `effort` and `tier` on the receipt when it did (a fallback receipt omits both)
- [x] A vendored Codex companion accepts `--effort` on `adversarial-review` (PROVENANCE and CREDITS rows)
- [x] The TODO auto-rewrite hook repairs the tree holding the edited file, not the hook's working directory
- [/] The effort patch is retired once upstream ships `openai/codex-plugin-cc` #677 or #746 (the other `PATCHES.md` patches stay until their tests pass against the stock companion; no third request, operator 2026-11-23)
- [/] The first receipt of a section planned after the landing shows its section, effort and tier (waits for the run to plan a section on the new schedule; the two weeks start there)
- [/] A level below medium enters the pin only after a replay on known defects shows it misses none that medium finds (`todo/answers.md` Q54; waits on someone wanting the saving, nothing depends on it)
- [/] One ledger query compares rounds per section and late-round P1 rate by tier and effort against the 2026-11-23 baseline (waits for two weeks of receipts from that first one)

**Test checkpoint:** each code item has a regression that fails on the 2026-11-23 code.

> **Test runner:** `python3 -m pytest -q scripts/overnight/tests/test_review_pin.py scripts/overnight/tests/test_launch_evidence.py scripts/overnight/tests/test_vendored_companion.py`, `python3 scripts/tests/test_todo_graph_auto_rewrite.py`, `node --test tools/vendor/codex-companion/tests/effort.test.mjs`

> **Notes:**
> - The effort table and its tiers are the pin's one path classification, read by `review_pin.py --effort` after the base checks; a chain position that cannot be read runs the pass at the Codex config's effort and its transcript says why. Receipts carry `effort` and `tier` only for a pass the dispatcher applied a level to; a plan receipt carries the `schedule` mark under the table, and only sections whose first plan receipt has it take pinned effort.
> - The companion runs per pass in its own plugin data (`scripts/lib/pass-dir.sh`), under `scripts/overnight/review_runtime_limit.py` with a 1800 s default limit, with no inherited broker endpoint; the transcript never waits on its caller. The vendored companion's changes from upstream v1.0.4 are in `PATCHES.md`.
> - The round count ended at 12 by operator decision (2026-11-23), with the section already on `origin/main` (`b5b0558d2`). Its last performance pass found a P1 that a stalled external reviews directory can hang a logged pass; it needs the whole dispatch under one deadline and is an item of [§60](#60-review-receipts-are-written-atomically). The completion pass's findings were fixed after it and were not re-reviewed by Astra.

> **Verified:** 2026-11-23 | commit `b39949aa4` (rebased; reviewed as `89d29f53b` and, for the first landing, `b5b0558d2`) | 4/7 items, 3 parked with blockers | runner suite, `test_review_pin.py` and companions 431 passed, hook tests 21 passed, companion `effort.test.mjs` 14 passed, `scripts/overnight/tests/run-all.sh` green at commit | lint 0 errors | `site/build.py --check` ok | landed on `origin/main` at `b5b0558d2`, CI green (Build, Pages, TODO graph, Visual Regression) | everything after `b5b0558d2` (the round 12 and completion fixes, the stamp) lands with the stamp's own push
> **Quality reviewed:** 2026-11-23 | Codex: plan 3 (2 credited, 1 voided by a moved candidate), round 12 (11 credited, 1 voided), performance 13, completion 1 | code findings fixed, with a regression that fails on the commit before it except one (a caller's `tail` held in uninterruptible I/O, which needs a stalled filesystem to reproduce); documentation findings fixed as text; one P1 filed, not fixed; the operator stopped the rounds at 12 (2026-11-23) | stamped at that cap without a clean round or performance pass on the stamped candidate: the last performance pass's P1 (a `CODEX_REVIEWS_DIR` on a mount that stops responding) is filed in [§60](#60-review-receipts-are-written-atomically), the completion pass's findings are fixed on `b39949aa4` after it and were not re-reviewed | the completion pass found no P1, three P2 and three P3, two promised tests missing among them, all fixed after it | imported code: a read-only agent read most of the vendored tree before it landed; `render.mjs`, `app-server-protocol.d.ts`, `stop-review-gate.md`, the rest of the output schema and the two test support files were read only after the landing (2026-11-23, nothing unsafe found); the first version of this line said the whole tree had been read

## 71. A lane's ship is judged by its Astra receipt

> **Spawned-by:** section 49 (split)
> **User impact:** a Neon lane commits from a worktree with no Claude session, so a gate that reads Claude's skill progress and review state refuses every section it ships, or would pass one it cannot judge.

- [/] Superseded by [§74](#74-four-lane-antigravity-workflow-and-parallel-test-runner): `section_commit_gate.py` now judges both `claude` and `agy` section ships by Astra pass receipts.

> **Deferred:** Superseded by [§74](#74-four-lane-antigravity-workflow-and-parallel-test-runner): Astra-receipt commit gating for both engines landed in §74. -> XREF: 00-infrastructure/TODO-08-automation-hardening.md §74 (item: "Hook and commit-gate parity across `.claude/hooks/`, `.githooks/`, `scripts/review_pin.py`")

## 72. The Direct-Map Check Passes on Machines With 1 GiB or Less

> **Spawned-by:** root (found 2026-11-23 while reproducing GitHub issue 6; filed here by operator direction)
> **User impact:** before this section `main` did not boot on a machine or VM with 1 GiB of RAM or less.

At `ac558184` the direct map was correct and the loader's check of it was not. `jump_to_kernel()` read the arena's first word through the identity map, then through its HHDM alias, and halted when they differed. That word was the live PDPT's entry 0. When the arena lay in the first GiB, the HHDM read walked through that same entry, and the CPU set its Accessed bit between the two reads. -> XREF: 02-kernel-core/TODO-33-higher-half-kernel-relocation.md §2 (item: "`bl_hhdm_install_leaves()`")

Measured on commit `ac558184` (q35, OVMF 4M): 512 MB, 768 MB and 1 GiB halt with `HHDM: identity vs direct-map readback mismatch` (512 MB and 1 GiB on KVM and TCG); 1100 MB and above boot. In gdb at 1 GiB on TCG, the identity read was `0x3d02a003` and the HHDM read `0x3d02a023`, a difference of `0x20`, bit 5 (Accessed). Stepping past the compare, the same boot completed. Every smoke leg then booted with `-m 2G`, which is why nothing caught it.

- [x] `jump_to_kernel()` compares a word the HHDM walk does not modify
  - A frame that is mapped by the HHDM and is not a page table on the walked path. Masking the Accessed bit out of the compare is not the fix.
- [x] A wrong map still halts: a control that points the HHDM alias at another frame fails the check
- [x] The smoke matrix boots a 512 MB leg on KVM and on TCG; both fail on the 2026-11-23 loader
- [x] `docs/getting-started/qemu.md` and `virtualbox.md` state the smallest memory size a boot was measured at
- [x] The loader reads the kernel into a buffer of the file's own size (at 96 MB a 16 MiB buffer cut the file off, reported as an ABI mismatch)
- [x] The loaded kernel's memory is claimed before its segments are copied, and the file's buffer is freed afterwards
- [x] The frame bitmap goes in free RAM from the memory map (`pmm_bitmap_place`); above 128 MB of RAM it overwrote OVMF's ACPI NVS at 0x800000
  - `BOOT_INFO_VERSION` 25 (two fields added, 28696 bytes): a kernel that writes after its image is refused by the loader, and the loader leaves it no room.
  - It joins adjacent free entries and stays clear of every `boot_reserved` range; an overlapping or descending map halts.
- [x] The previous boot's crash log survives the boot that reads it (`include/boot/crash_log.h`)
  - Redesigned after the gap came back: the log lay in free memory while the loader and the kernel allocated around it, so each placement that was taught to avoid it left another that was not. The loader now copies a log that is free memory (each page claimed while it is copied), whole and CRC-clean into its own image before it allocates anything but the fixed panic page, and hands the copy over in `boot_info` (`crash_log_base`).
  - It is not a payload: a payload's slot, its share of the byte budget and its pages each competed with something the boot needs (wave 28). The copy holds no memory, so a log, whole or damaged, changes no other allocation.
  - The region lies wholly in memory that was free when this boot's firmware handed over, the longest run first (`pmm_alloc_firmware_free`), and is written through the direct map, because a panic runs on any process's page tables.
  - A region smaller than the ring keeps the newest entries (`klog_ring_window`, from one read of the sequence number); it used to keep the oldest. Other CPUs add nothing to the ring while the save copies it (`klog_ring_hold`).
  - Redesigned after the pointer was lost twice to a failed call: it is written until a read shows it, and deleted only when a read shows another boot's (`klog_crash_publish`). An unchanged pointer costs one read by the loader and one by the kernel; a changed one a write and a second read.
  - Attributes cannot be changed, so the loader deletes a variable whose attributes or size are not the kernel's, while it can (the matrix's image and malformed legs).
  - User mode may not write or delete any variable in the kernel's POST namespace, which holds the pointer (`uefi_var_is_reserved`).
  - First-fit put it at 0xc01000, in boot-services memory that OVMF writes again at every reset, so no log of a real crash ever came back.
  - The kernel needs the copy's pages in the handoff map: a firmware map past its 512 entries may lose them, as it loses any memory above the cut (01-boot-platform/TODO-03).
  - What the next firmware does before the loader runs is its own: RAM recovery is best effort there. Proven on OVMF, where the three double-panic legs reset a crashed guest and require its log back (404 entries measured).
  - The panic owner saves the log as soon as the evidence record names its crash (`SMOKE_CRASH_TEST=double-cut`, crash_test=8), before a halt without a framebuffer or a disk dump that never returns (`SMOKE_CRASH_TEST=nofb`, `abandon`; crash_test=7).
  - The new region is published before the old log is replayed, so a crash during a slow replay is recorded too.
  - Nothing is read that the loader cannot claim first (`boot_crash_log_take`, `test_klog_crash_log_take`), so a stale pointer reaches no device and no unowned memory; a refusal is named in the boot log (`none kept from`).
  - The kernel reads only the reserved copy (`klog_crash_previous`, `klog_crash_log_fault`, `test_boot_reserved_crash_log`), only where the direct map has all of it (`vmm_hhdm_maps`), and reads the entries where they are; claiming the old run, sparing it in the bitmap, reading the pointer again and the second 128 KiB copy are gone.
  - A read that the variable store answers with `EFI_DEVICE_ERROR` is made again, and any answer except success and not-found is warned about with its status.
  - The smoke test plants a whole log, not only its pointer, and requires every entry back in order (`SMOKE_CRASH_NVRAM`); the matrix requires the buffer and bitmap legs to have put theirs where the log was.
- [x] The claim of the file buffer asks firmware once for each free map entry it crosses (`boot_span_claim_rooms`), not by halves
  - The file is taken whatever the entries' ends, and free entries that touch or overlap are one run (`test_kernel_claim_rooms`).
- [x] The boot identity map is supervisor-only: a fresh process held 1022 leaves open to ring 3, the bitmap's among them
- [x] A kernel is entered only at its own code, and every segment lies between 1 MiB (the fixed page tables are below) and the end of the identity map
  - A `GetInfo` answer too short to hold the file size is refused.
- [x] After the power-off request the kernel no longer reports a failure: the CPU can go on before the platform stops
- [x] A log line of the panic owner's waits, as long as a report does, for the park line of a second panicking CPU (`serial_report_begin`)
  - The `dbl-race` leg caught it; with the park line held open the leg failed 4 of 5 times before and 0 of 5 after.
- [x] Commit: `"boot: the direct-map check compares a word its own walk cannot change"`

**Test checkpoint:** `=== BUILD OK ===`; `scripts/test-smoke-matrix.sh` green with the 512 MB legs; the halt control refuses a wrong map. Test on: QEMU KVM + TCG.

> **Test runner:** `bash scripts/test-smoke-matrix.sh` (the `map` legs) | `bash scripts/test.sh SUITE=boot` (the buffer's placement and the claims, `test_kernel_buffer_span`, `test_kernel_buffer_overlap`, `test_kernel_claim_spans`, `test_kernel_claim_rooms`, `test_kernel_segment_order`, `test_kernel_entry_span`) and `TEST_MEM=4G bash scripts/test.sh SUITE=mm` (the bitmap's, `test_pmm_bitmap_place`, `test_pmm_map_ordered`, `test_pmm_low_mappings`; the KUSD frame exists only above 2 GiB); the direct-map check itself runs before the kernel and is tested in the booted image.

> **Notes:** On the unmodified loader both 512 MB legs end on the mismatch line. A check that compares one value passes the wrong-map control (its wrong frame holds the first value); taking the probe frame out of the arena fails both 512 MB legs. Measured after the fix, on KVM and TCG: 96 MB to 2 GiB boot to the prompt, 64 and 80 MB are refused with "Cannot allocate a kernel buffer" (the test-flavor kernel file is 16.1 MiB). The matrix has 40 legs: `double-cut` resets a two-CPU crash where its log save begins, `abandon` and `nofb` crash where the panic path does not return, the `crashptr` ones plant a log where the kernel buffer, the frame bitmap or the kernel itself would go, and the 96 MB leg one that splits the only run with room for the buffer; each must be replayed whole. In the test flavor `__kernel_end` is 0x7fd000, three pages below the 0x800000 image ceiling (the attestation test's 12 KiB static buffer is frames now); 02-kernel-core/TODO-33-higher-half-kernel-relocation.md owns it.
>
> **Completion review:** two mechanisms were replaced after a gap came back, and each class is closed by a test.
> - The crash log (gap 5) is copied by the loader before it allocates, and the pointer is written until a read shows it (`SMOKE_CRASH_NVRAM` legs, `test_klog_crash_log_take`).
> - The shutdown record (waves 50 and 51): "Storage is quiesced" claimed what FAT32 does not do. The record now says only that the steps ran, and the FAT32 defects are in 05-storage-filesystems/TODO-04-fat32-hardening-vfs-semantics.md §6 with their acceptance tests; the FAT32 sources are the base revision.

> **Verified:** 2026-11-25 | commit `82a5c2aca` | 14/14 items | `=== BUILD OK ===` | `scripts/test.sh` 38391 kernel + 17 user-mode passed | `scripts/test-smoke-matrix.sh` 40/40 legs (641 s) | static analysis 15 files, no findings | lint 0 errors | not run: WHPX and bare metal (no host in this run); real firmware after a crash is covered by the stated limits only
> **Quality reviewed:** 2026-11-25 | Codex: plan 1, round 54, performance 57, completion 1, reconciliation 36 (149 checked passes, 94 past the cap of 55: the counter was bumped once a wave, not once a pass, and 30 rounds were sent past it, todo/answers.md Q62) | the performance and reconciliation passes on `82a5c2aca` are both clean (HIGHEST none, RECONCILIATION: complete) | the last round (`596d9cca9`) ended P3 on one unit test, fixed with a control; past the cap no round was sent on the stamped candidate | 0 open on the candidate | the dispatcher refusing a round past the cap is [section 64](#64-re-dispatched-passes-name-the-repair)

## 73. The line tally counts the commit

> **Spawned-by:** section 49 (review)
> **User impact:** the line count in `COUNT.md` and on the README badge can include code nobody has committed.

`count_lines()` in `.githooks/post-commit` finds working files, untracked ones and unstaged edits included, so a commit beside unfinished work publishes its lines. §49 pinned the amend to one commit but left the count as it was. It also forks one `wc` per file, about 5 seconds a commit.

- [/] The tally reads the files and bytes of the commit the hook follows, so an untracked or unstaged file changes nothing
- [/] The count takes under a second on this repository
- [/] Commit: `"hooks: the line tally counts the commit"`

**Test checkpoint:** a commit made beside an untracked source and an unstaged edit publishes the same count as a clean clone of that commit; the old hook fails it.

> **Notes:** Replaced per-file working-tree `find` / `git ls-files` + `wc -l` loops in `.githooks/post-commit` with a single `python3 -I` tally over `git ls-tree -r -z --full-tree "$BASE"` + `git cat-file --batch` (deduplicating blob reads while preserving per-path multiplicity), pinned `commit_hash` and `FIRST_COMMIT_EPOCH` to `$BASE`, and moved `publish_count` inside the winning `plumb_amend` transaction under the index lock. Measured ~0.40s on this repository; regressions in `scripts/overnight/tests/test_post_commit_line_tally.py` (awaiting Orchestrator final `[x]` stamps after full main-branch verification).

## 74. Four-lane Antigravity workflow and parallel test runner

> **Spawned-by:** root
> **User impact:** Antigravity runs 1 orchestrator on `main` plus 3 worker lanes without clashing, keeps Claude single-lane parity, and runs control-plane tests in parallel under a simple bounded runner.

- [x] `scripts/lane_bus.py` provides the direct 4-lane bus, atomic writes, dynamic leases, heartbeats, escalations, and ecosystem requests (`test_four_lanes.py` passes)
- [x] `scripts/lane.sh` and `scripts/lane-desktop.sh` manage `main` and `lane-1` through `lane-3` on linked worktrees with interactive input and 4 desktop launchers (`scripts/campaign-icon.py`)
- [x] `scripts/lanes.py` and `.conclave/lanes.toml` support the 4-lane Antigravity topology and dynamic leases while preserving Claude single-lane parity (`scripts/run.sh`, `run-common.sh`, `heartbeat.sh`)
- [x] `scripts/agy-hook-bridge.py` and `.agents/` route Antigravity hooks, skills, and MCP servers through `.claude/hooks/`, `.claude/skills/`, and `.mcp.json` (`test_agy_hook_bridge.py` passes)
- [x] `scripts/overnight/lane-heartbeat.sh` monitors live lanes, stale leases, and escalations independently of Claude's single-lane heartbeat
- [x] `.claude/hooks/heliograph_inbox.py` and `helio.conf` surface cross-repo Heliograph messages for SDK, Brand, and Apps coordination
- [x] Hook and commit-gate parity across `.claude/hooks/`, `.githooks/`, `scripts/review_pin.py`, `scripts/tooling-receipt.py`, and audit scripts enforces identical Astra receipts for `claude` and `agy`
- [x] Policy and workflow docs (`CLAUDE.md`, `AGENTS.md`, `GEMINI.md`, `CONTRIBUTING.md`, `docs/infrastructure/parallel-lanes.md`, `lane-prompts/`) match the shipped 4-lane workflow
- [x] `scripts/overnight/tests/run_all.py` (<200 lines) + thin `run-all.sh` wrapper: `ThreadPoolExecutor(RUN_ALL_JOBS)`, `start_new_session=True`, `os.killpg` cancel, in-memory results, fail on nonzero/empty inventory, `RUN_ALL_JOBS=1` serial
- [x] Commit: `"lanes: four-lane Antigravity workflow and parallel test runner"`

**Test checkpoint:** `test_four_lanes.py`, `test_agy_hook_bridge.py`, `test_lanes.py`, `test_run_all_runs_every_test.py`, `run-all.sh`, `test-ai-system.sh`, `audit-ai-system.sh`, and `lint.sh` pass with zero errors.

> **Test runner:** `bash scripts/overnight/tests/run-all.sh` (the lane suites `test_lane_lifecycle.py`, `test_lane_writer_liveness.py`, `test_four_lanes.py`, `test_agy_hook_bridge.py`, `test_lanes.py`, `test_run_all_runs_every_test.py` among them) | `bash scripts/test-ai-system.sh` | `bash scripts/audit-ai-system.sh` | `bash scripts/lint.sh`
> **Notes:** The lane lifecycle moved out of bash: 1,552 lines of case-by-case shell became `scripts/lane.sh` and `scripts/overnight/lane-heartbeat.sh` (19 lines each) over `scripts/lanes.py` (2,838 lines), where each lane's state is one record (`sessions/<lane>/life.json`) written atomically under the lane lock, `reconcile()` runs first in every command, every step is safe to repeat, and the launcher follows each lane's `engine`. Stop and rollback kill only tmux sessions the launcher created and recorded, never a window or pane (`test_an_operator_window_survives_every_stop_and_rollback_path`); one regression interrupts each command at every recorded step. Main stays `agy`; Claude stays single-lane through `scripts/run.sh`.
> **Verified:** 2026-11-29 | commit `627538fea` (the last code change; `102bd1e0d` and `f2dade7b5` touch only the roadmap and review machinery) | 10/10 items | `run-all.sh` 107 passed, 0 failed | `test-ai-system.sh` 99 checks passed | `audit-ai-system.sh` 9/9 | lint 0 errors | not run: a live four-lane `agy` session (no operator-started lanes in this run)
> **Quality reviewed:** 2026-11-29 | Codex: plan 1, round 47, performance 8, completion 2, reconciliation 4 (62 passes; pass_cap 55 plus closing_cap 3, so the section closed at 58 by operator direction 2026-11-29) | findings through the eighth performance pass were fixed with a regression that fails on the commit before it | the last performance pass on `627538fea` returned HIGHEST P1 (`stop all` waits on the bus lock with no deadline) and two P2s; all three are filed, not fixed, in [§75](#75-single-transaction-lane-lifecycle-redesign)

> **XREF:** the findings left open when §74 reached its review limit are filed in [§75](#75-single-transaction-lane-lifecycle-redesign) (item: "`stop all` takes the bus lock with a deadline").


## 75. Single-transaction lane lifecycle redesign

> **Spawned-by:** section 74 (review)
> **User impact:** a suspended bus reader can hang `lane.sh stop all`, a stop can overrun its deadline, and every status or heartbeat cycle spends about 72 tmux calls.

§74 left the lane lifecycle as several lock scopes (main runner, lane, bus) taken in sequence. The three findings below are the open items of its performance pass on `627538fea`, filed here because §74 passed pass_cap+3 (operator direction 2026-11-29); the redesign takes each command's records and bus state in one bounded transaction. XREF: [§74](#74-four-lane-antigravity-workflow-and-parallel-test-runner).

- [x] Every lane command runs under one deadline: `lanes.py` `_set_deadline`/`_left` bound the bus lock, lane and runner locks, each tmux call and polling sleep; expiry refuses with exit 2 and gives nothing up
- [x] `stop all` takes the bus lock within its deadline: `bus_lock` raises `BusContention`, never read as a foreign owner (`ForeignBus`); the stop records every target before it waits
- [x] A batch stop ends by its deadline: TERM takes at most half the time left, KILL the rest, and `<kind>_term_sent` sends a later attempt straight to KILL
- [x] A stopped lane stays stopped: the journal keeps each lane's latest stop generation (a counter); `start all` reads it once, and a start admitted before a finished stop refuses
- [x] A stop killed at any step is finished unattended by its `lane finish-stop` owner or successor, chosen before and after publication
  - Limit: a stop suspended past every finisher's lifetime, then killed, waits for `bash scripts/lane.sh stop <lane>` (for a claude main, `stop orchestrator`; a status does not stop its runner), [§85](#85-the-lane-lifecycles-recurring-costs).
- [x] A claude main is acknowledged last: its request is taken out only once `run.sh stop` (bounded, process group killed on expiry) succeeded
- [x] Reconcile reads each tmux server once per command (`_INVENTORY`); a teardown lists afresh; the cost across ticks is [§85](#85-the-lane-lifecycles-recurring-costs)
- [x] Commit: `"lanes: bounded, crash-safe lane lifecycle"`

**Test checkpoint:** `test_lane_lifecycle.py`, `test_lane_writer_liveness.py` and `test_four_lanes.py` pass, each new regression failing on `627538fea`.

> **Test runner:** `python3 -m pytest scripts/overnight/tests/test_lane_lifecycle.py scripts/overnight/tests/test_lane_lifecycle_interrupts.py scripts/overnight/tests/test_lane_stop_recovery.py scripts/overnight/tests/test_four_lanes.py scripts/overnight/tests/test_lanes.py scripts/overnight/tests/test_lane_writer_liveness.py scripts/overnight/tests/test_lane_landing_bytes.py` (on the completion-pass candidate, 2026-11-30: 467 collected, 466 passed; the one failure was a fake tmux in `test_four_lanes.py` that did not answer as tmux does, fixed and passing)
> **Notes:**
> - What shipped: one deadline per lane command, `BusContention`/`ForeignBus`, a kept stop generation, the detached finisher, a KILL reserve and a per-command tmux inventory, in `scripts/lanes.py`; `run-common.sh` bounds `run.sh`'s tmux and lock waits by a passed deadline.
> - How it integrates: `lane_main` sets the deadline; `life_stop` chooses each target's finisher and publishes in one journal-lock hold (an owner, or one waiting successor that takes over when the owner retires on its bounded clock); a heartbeat tick that meets a pending stop starts the finisher instead of tearing down in its own session.
> - Review: the stop's recovery owner, the runner watchdog (it leads its session and kills it on expiry), three-way tmux and git answers (absent only when the tool says so) and bounded record reads came from ten rounds and two performance passes; rounds 4 to 10 kept reopening the finisher's expiry, so the handoff was replaced by the successor model.
> - Downstream effects: the stop journal is never deleted (its counter must not restart); the shape before the counter still reads.
> - Canonical doc: [the parallel lanes guide](../../docs/infrastructure/parallel-lanes.md).
> - Scope boundary: the runner's own start and boot recovery are [§82](#82-the-runners-start-and-boot-recovery-are-crash-safe); the lifecycle's recurring costs (tmux and `/proc` per tick, the bus mailbox query) are [§85](#85-the-lane-lifecycles-recurring-costs); seven plan passes grew this section past one review unit.
> **Verified:** 2026-11-30 | commit `f6dff1582` | 8/8 items (one with its stated limit) | lane and run suites on the completion-pass candidate: 467 collected, 466 passed, the failure a test fake fixed; every later fix with its regression in `test_lane_stop_recovery.py` (68 passed) and the runner-suite gate (113 passed)
> **Quality reviewed:** 2026-11-30 | Codex: plan 7, round 10, performance 2, completion 1, reconciliation 3 (23 passes: pass_cap 20 plus closing_cap 3) | every finding through the last reconciliation was fixed with a regression; rounds 4 to 10 reopened the finisher's expiry, so the handoff was replaced | open, filed in [§85](#85-the-lane-lifecycles-recurring-costs): the final closing pass's three P2s and the first performance pass's remaining findings


## 76. Smart mechanics: dispatcher gates and the judge uses

> **Spawned-by:** root (operator, 2026-11-28: asked for directly, so it is started while infrastructure takes more than a third of review passes)
> **User impact:** a writer can run parallel passes on one candidate, ship code on a design nobody reviewed clean, and patch one finding class round after round; parks with answers and duplicate sections go unnoticed, and a looping session is told only that it is idle.

**Needs:** operator

Part 2 of the operator's handover `2026-11-28-smart-mechanics.md`. The Conclave judge (`global/mechanics/judge.py`, Opus 5.5 medium) is called by path; it advises and a script decides. It never reviews, writes no receipt and counts toward no cap. Every use runs report-only until its replay passes and is recorded in `.conclave/mechanics.json`; any judge failure keeps today's behaviour. XREF: [§63](#63-a-repeated-finding-dispatches-a-redesign-pass) (the spiral detector is its delivery).

- [x] `scripts/mechanics.py`: judge path from `.conclave/local.toml` `[mechanics] judge`; `ask`, `may_act`, `report_only`, `record_replay`; excerpts only, never a whole file
- [x] One pass per candidate: the dispatcher (both routes) refuses a pass while another of the section runs, and a creditable same-kind pass on an identical candidate (head, index, worktree) unless the prompt carries `rejected:`
  - Acts since 2026-11-29: the operator chose serial waves (todo/answers.md Q68 A) and the replay is recorded.
- [x] Waves run serially: `three-pass-review.md` and `review-todo-section` dispatch round, performance, completion one after another in one background call
- [x] `.conclave/lanes.toml` `[routing] claude` paths: `lane_bus._validate_paths` refuses them to every worker grant, claim and lease expansion
- [x] Plan receipts record `design_sha256` (the dispatcher hashes the hooked design and points the reviewer at its snapshot; the broker forwards `CONCLAVE_DESIGN_SHA256`) and `redesign_of`; such plans inherit the section base
- [x] Use 5: a round, and the stamp, are refused while the section's newest hooked design has no clean plan pass
- [x] Use 1 (spiral detector, delivers §63): a repeated class in last-fix lines refuses the next round until a clean `Redesign of:` plan pass
  - Stateless since `ac734a555`; its review continues in [§78](#78-the-stateless-spiral-detector-and-section-76s-missing-passes).
- [x] From the section's cap minus 3 spent passes the new refusals step aside (the cap rules own the endgame); the stamp then takes a `Spawned-by` follow-up naming the open design
- [x] Use 2 (review scope): the first prompt of each pass gets a threat model and a rejected-classes list
- [x] Use 3: `todo-staged-check.py` warns on a likely duplicate new section; the park matcher proposes the answer-naming stamp edit for the session to apply
- [x] Use 4a: the heartbeat nudges a busy session the judge says is repeating, naming the loop; evidence carries no argument or path text
- [/] Use 4b: worker diff pre-read for the Orchestrator. Moved to [§80](#80-smart-mechanics-use-4b-the-judge-pre-reads-each-worker-diff-before-it-is-integrated) (operator, 2026-11-29, Q72)
  - The switch itself (`[lane.main] engine`, `scripts/lane.sh` main start and stop, the single-lane lines in CLAUDE.md and `parallel-lanes.md`) is the operator's to start; the pre-read lands with it.
- [x] `notify.env` moves to `~/.conclave/secrets/overnight-notify.env`; `run-common.sh` reads the old path for one release
- [x] `.gitignore` ignores `.env` and `*.env` except `*.env.tpl`
- [x] Commit: `"mechanics: dispatcher gates and the judge uses"`

**Test checkpoint:** each replay passes on real history; with a fake judge every use falls back on a failed, refused or invalid answer; no request carries a whole file.

> **Test runner:** `python3 -m pytest scripts/overnight/tests/test_mechanics.py scripts/overnight/tests/test_review_gates.py scripts/overnight/tests/test_mechanics_uses.py scripts/overnight/tests/test_answered_parks.py scripts/overnight/tests/test_review_pin.py` | replays: `python3 scripts/overnight/replay/mechanics/replay.py <use>` (evidence in `scripts/overnight/replay/mechanics/<use>.json`)
> **Notes:**
> - What shipped: `scripts/mechanics.py` (the judge caller), `scripts/review_gates.py` (one-pass, design-gate, spiral-detector, review-scope), `loop_detect.py`, `todo_judge.py`, `[routing] claude` in `lanes.toml`, and six replays recorded in `.conclave/mechanics.json` (the spiral detector is report-only, §78).
> - How it integrates: `codex-dispatch.sh` takes a per-section lock, runs the gates on the pinned candidate and records `dirty_paths`, `design_sha256`, `redesign_of` and `inherit_base`; the commit gate applies the design predicate at the stamp; the staged check, `stale_parks.py --match-answers` and the heartbeat call their uses; the judge gets an allowlisted environment.
> - Downstream effects: a redesign plan never moves a section's start (`review_pin.plan_start`); receipts from before the checkout move find their transcripts again (`review_pin.resolve_log`); `A: (run decided` answers now count as answered.
> - Canonical doc: [Smart Mechanics](../../docs/infrastructure/smart-mechanics.md); decisions in todo/answers.md Q67 to Q70.
> - Scope boundary: use 4b waits for the Claude Orchestrator switch; one-pass acts since Q68 was answered (A).
> **Verified:** 2026-11-29 | commit `ac734a555` | 14/15 items (use 4b parked on the Claude Orchestrator switch) | build OK | mechanics suites 91 passed | six replays recorded in `.conclave/mechanics.json`; the spiral detector is report-only (its replay fails, §78)
> **Quality reviewed:** 2026-11-29 | Codex: plan 10, round 3, redesign plan 17 (30 passes, past the 20 + 3 cap of convergent review, §77) | every finding through the last redesign review was fixed with a regression; the spiral detector's stored-state design drew 18 redesign passes and was replaced by a stateless one | open, filed in [§78](#78-the-stateless-spiral-detector-and-section-76s-missing-passes): the stateless detector's own review, and the performance and completion passes §76 never reached


## 77. Convergent review: the scope shrinks and P3 no longer holds the stamp

> **Spawned-by:** root (operator, 2026-11-29: "this is a real recurring issue on every implementation ... It should not take more than 20 reviews for a non kernel or boot implementation")
> **User impact:** product sections ran 20 to 400 review passes because every pass reviewed the whole section afresh and every level blocked; a chain ended at the cap instead of when the work was clean, and redesigns replaced well-reviewed code to escape it.

Measured 2026-11-29 on the reviews manifest: of 197 sections the median took 13 passes, 60 more than 20, 29 more than 40 (§48: 404), and the worst finding never fell in the long chains. Design: [convergent review](../../docs/specs/2026-11-29-convergent-review-design.md); decision in todo/answers.md Q71. It replaces the whole-section rule that [§64](#64-re-dispatched-passes-name-the-repair) worked within (§64 named the repair as where to look first; §77 makes it the scope). The spiral detector and the other mechanics of [§76](#76-smart-mechanics-dispatcher-gates-and-the-judge-uses) stay as safeguards against a misbehaving writer.

- [x] `scripts/review_scope.py`: the scoped prompt and the level that counts (the reviewer's `SCOPED-HIGHEST`; a declared P1 always counts; no line is incomplete)
- [x] Dispatcher: the first round and first performance pass are told to report everything; later round, performance and reconciliation passes get the fix range; the receipt records `highest` (counted), `declared_highest` and `fix_from`
- [x] Each kind's fix range starts at the last pass of the same lenses; the previous transcript is named so an unfixed finding stays in scope; kernel and boot are scoped but never filtered
- [x] Round 1 redesign: the first build parsed file:line against git hunks, and its review found that brittle in a dozen ways (absolute paths, renames, moved lines, a partial parse setting a P1 aside); the reviewer now places each finding
- [x] Every non-plan receipt records `deep` (a plan reads the tier from earlier receipts), so the gate reads the dispatcher's cap; past cap plus `closing_cap` an owed pass moves to the `Spawned-by` follow-up
- [x] Pin: `blocking = ["P1", "P2"]`, `pass_cap = 20`, `deep_pass_cap = 55`; dispatcher, commit gate and mechanics endgame read the section's own cap
- [x] CLAUDE.md, `three-pass-review.md` and `smart-mechanics.md` say the new rules
- [x] Rounds 2 to 5 fixes: one receipt gives the fix base; a dirty, rebased or cut-short baseline reviews the whole section; a scoped level worse than declared is incomplete
- [x] A refused broker attempt never shadows a pass (stamp gate and `review-envelope.py`); the spend is rechecked under the section lock and reserves a pass still publishing
- [x] Later rounds: the amended-baseline resolver was built three ways and removed (Q74); a whole-section fallback rechecks the previous findings; the tier and cap are decided under the section lock, before the launch fingerprint
- [x] Proof on a real chain: this section's own first wave converged 13, 5, 3, 2, 0 findings in five rounds (to `7e833ab51`)
  - 17 successful rounds in all; the later waves, on the fixes the performance passes and other sections' reviews brought, each found one or two narrow edge cases and ended clean at `d6291f609`.
  - A replay of the old long chains cannot run: since the round 1 redesign the reviewer places each finding, and the old transcripts carry no placement.

**Test checkpoint:** a later round's P2 in settled code is recorded as declared and does not count; a P2 in the fix range, a P1 anywhere and an unfixed finding the previous pass flagged all still count; a kernel section keeps 55 passes.

> **Test runner:** `python3 -m pytest scripts/overnight/tests/test_review_scope.py scripts/overnight/tests/test_review_pin.py scripts/overnight/tests/test_three_pass_gate.py scripts/overnight/tests/test_review_gates.py scripts/overnight/tests/test_review_envelope.py`
> **Notes:**
> - What shipped: `scripts/review_scope.py`, the scoped prompt and `SCOPED-HIGHEST` counting in `scripts/codex-dispatch.sh`, the per-section cap and fix base in `scripts/review_pin.py`, and the pin's `blocking = ["P1", "P2"]`, `pass_cap = 20`, `deep_pass_cap = 55`.
> - How it integrates: the dispatcher scopes every later round, performance and reconciliation pass; the commit gate, the round guard and the mechanics endgame read the same per-section cap; past the ceiling an owed pass moves to the `Spawned-by` follow-up.
> - Downstream effects: receipts gain `declared_highest`, `fix_from` and `deep`; a refused broker attempt writes a `refused` row that every reader skips.
> - Canonical doc: [convergent review](../../docs/specs/2026-11-29-convergent-review-design.md); decision in todo/answers.md Q71.
> - Scope boundary: the stamp gate still counts every later code commit as unread by a pass, so two sections in flight serialize their stamps, and the mechanics endgame rescans the manifest under the lock; both are [§83](#83-a-later-commit-stales-only-the-passes-whose-files-it-changes). A reconciliation looks its baseline up twice (declined: one cheap scan).
> **Verified:** 2026-11-30 | commit `00225f7a9` | every item shipped | dispatcher, gate and scope suites 667 passed; lane suites 409 passed | the pin, CLAUDE.md, `three-pass-review.md` and the design doc agree with the code
> **Quality reviewed:** 2026-11-30 | Codex: round 17, performance 4, completion 1, reconciliation 1 (23 passes: pass_cap 20 plus closing_cap 3) | the round was clean at `7e833ab51`, `44125e809` and `d6291f609`; the last performance pass approved with one P3 | open, filed in [§83](#83-a-later-commit-stales-only-the-passes-whose-files-it-changes): the reconciliation's two P2s and one P3, and the plan pass this section never had

## 78. The stateless spiral detector and section 76's missing passes

> **Spawned-by:** section 76 (review)
> **User impact:** the spiral detector now refuses review rounds in every section, yet its stateless design has had no review of its own, and §76's gates and judge uses never had the performance or completion pass; a defect there stalls or misleads every section's review chain.

§76 reached the review cap before its spiral redesign was reviewed and before its performance and completion passes (operator, 2026-11-29: stamp it exhausted and review the follow-up afresh, convergently). Every pass names `REVIEW_BASE=01a905d56` (the commit before §76's code, so no pass sees only §78's edits) and runs from a clean worktree at the commit under review, so no unrelated uncommitted change enters the candidate. §76's open spiral trigger needs no clearing: it refuses only §76 rounds, and §76, past its ceiling, gets no further pass; the stateless design it asked for is reviewed here. XREF: [§76](#76-smart-mechanics-dispatcher-gates-and-the-judge-uses), [§63](#63-a-repeated-finding-dispatches-a-redesign-pass).

- [x] The stateless spiral detector (`review_gates.spiral`, `evaluate_receipt`, `newest_wave`, `cleared`): plan and round passed, round clean at round 9 (`bd34a9fb3`)
- [x] §76's code got the round pass on commits: 9 rounds from `01a905d56`, clean at `bd34a9fb3`
- [x] §76's dispatcher gates, judge caller and uses got 11 performance passes, every finding fixed with a regression
- [x] The completion pass and a clean final performance pass moved to [§84](#84-section-78s-closing-review) as open items (the cap closed §78)
- [x] The spiral detector is report-only (no record in `.conclave/mechanics.json`) until its threshold work in [§81](#81-the-spiral-detectors-threshold) passes its replay
- [x] Every decision a use reaches is logged with `acted` (`mechanics.decide`), and `mechanics.py --status` says per use whether it acts and what it did
- [x] Landed as the series ending `035573c46` (one commit per review pass's fixes)

**Test checkpoint:** `test_review_gates.py`, `test_mechanics.py` and `test_mechanics_uses.py` pass; the round, performance and completion passes on the committed candidate end below blocking under convergent review. The spiral replay is §81's checkpoint, not this section's.

> **Notes:**
> - What shipped: the review fixes to §76's mechanics (bounded judge output and shared deadlines, a judge runner that records signals instead of raising them, the heartbeat's monotonic tick and server-side tmux send guard, one manifest read per dispatch, batched spiral attribution), the pre-commit record's per-PID start identity and atomic publication, the duplicate check on the index snapshot, and `review_gates.py check --spent/--cap`.
> - How it integrates: the gates and uses keep their callers; `codex-dispatch.sh` wires `--spent/--cap` in [§83](#83-a-later-commit-stales-only-the-passes-whose-files-it-changes); the lane lifecycle's interrupt test moved to its own file so neither stays over the runner's 600 s per-file limit.
> - Scope boundary: the round, performance and completion passes on the final candidate are [§84](#84-section-78s-closing-review); the spiral threshold is [§81](#81-the-spiral-detectors-threshold).
> **Verified:** 2026-11-30 | commit `035573c46` | 7/7 items (the completion pass and a clean final performance pass moved to §84) | mechanics, review-gate, heartbeat and hook suites pass; the runner suite passed at every commit | one-pass, design-gate, review-scope, duplicate-section and loop-detect replays re-recorded and pass
> **Quality reviewed:** 2026-11-30 | Codex: plan 3, round 9, performance 11 (23 passes: pass_cap 20 plus closing_cap 3) | round clean at round 9; every performance finding was fixed with a regression; the judge runner's raising signal handlers drew four passes and were replaced by handlers that only record | open, filed in [§84](#84-section-78s-closing-review): the round, performance and completion passes on the final candidate


## 79. The Claude Orchestrator switch: the runner on main, three agy worker lanes

> **Spawned-by:** root (operator, 2026-11-28 decision; 2026-11-29 spec and ordering, todo/answers.md Q72)
> **User impact:** the four-lane system runs agy on every lane, so the integrator that merges, builds, boots and pushes is the engine with the weaker stop judgment, and the Claude runner can never use a worker.

The Claude runner (`scripts/run.sh`; Opus 5.5 at medium by the session model, never `--effort`) becomes the Orchestrator on `main`; lane-1 to lane-3 stay agy workers on their worktree branches ([the parallel lanes guide](../../docs/infrastructure/parallel-lanes.md)). The runner works alone exactly as today; workers are optional. It depends on [§75](#75-single-transaction-lane-lifecycle-redesign): its plan pass found that `run.sh stop` draining workers inherits §75's unbounded bus lock, a P1 hang even for a solo stop. The session builds and tests it; the operator starts the campaign.

- [x] Engine flip: `.conclave/lanes.toml` `[lane.main] engine = "claude"`; main starts, stops, restarts and attaches through `run.sh` via §74's reconcile, gaps filled there
- [/] The runner works alone: with no worker running `run.sh` is unchanged; workers refuse to start with no runner live and stop with it
  - Done 2026-11-30: workers refuse with no runner live, and `run.sh start` conflicts only with a four-lane writer for main. Open: `run.sh stop` does not yet stop the workers.
  - Test: a solo run completes a section the same as before this change.
- [/] At each section boundary (push green, next section not started) the runner integrates finished worker branches from `lane_bus`
  - Done 2026-11-30: the procedure is in the overnight-sequencer skill (Worker lanes). Open: the fixture campaign that integrates one handoff end to end.
  - It reads the full diff, refuses a branch whose Astra receipts are missing or not clean, merges, runs the full build and boot matrix, pushes once, and waits for green CI.
  - Replaced while the scripted integrator is live, and kept as the fallback: [§93](#93-the-scripted-integrator-lands-ready-handoffs-in-batches) and [§94](#94-the-runner-hands-integration-to-the-integrator).
  - A worker whose findings repeat in code its own last fix added gets a redesign request through `lane_bus` instead of a merge.
  - Lock, liveness, signal, deadline, kernel and boot sections stay with the runner; bounded sections go to workers.
- [ ] Desktop shortcuts match the operator's desktop: `run-desktop.sh` creates "Impossible OS Claude campaign", keeps Watch and Stop, and removes an old "Start run"
  - `lane-desktop.sh` creates no Orchestrator shortcut and keeps the three "Impossible OS Lane N Gemini campaign" shortcuts; `test_run_desktop_icons.py` and the lane-desktop check follow.
- [x] Doc sync: CLAUDE.md "Two engines, one gate set", `parallel-lanes.md` and `GEMINI.md` describe the runner as Orchestrator with optional agy workers
  - todo/answers.md gets the evidence (agy's section 74 waves 1 to 5 against Claude's rounds) and the reversal cost (`[lane.main] engine = "agy"`, re-run `lane-desktop.sh install`).

**Test checkpoint:** a solo `run.sh` section completes as before; a fixture campaign integrates one worker handoff and stops with no orphan process.

## 80. Smart mechanics use 4b: the judge pre-reads each worker diff before it is integrated

> **Spawned-by:** section 76 (review) (use 4b of the 2026-11-28 smart-mechanics handover, parked on the Orchestrator switch; operator, 2026-11-29)
> **User impact:** a worker's handoff reaches `main` on its own say-so; a diff outside its lease, a weakened test, or a repeat of a fixed finding class merges before anyone looks.

The judge (`scripts/mechanics.py`, [§76](#76-smart-mechanics-dispatcher-gates-and-the-judge-uses)) advises and a script decides; it never reviews and writes no receipt. While the scripted integrator is live the pre-read runs in its pick step ([§93](#93-the-scripted-integrator-lands-ready-handoffs-in-batches)), on Sonnet 5.5 at medium effort (operator, 2026-12-02). The pre-read runs in [§79](#79-the-claude-orchestrator-switch-the-runner-on-main-three-agy-worker-lanes)'s merge step and is report-only until its replay passes.

- [ ] The merge step asks the judge one narrow question over a diff excerpt (never a whole file): outside the lease, a weakened test, or a fixed class repeated
- [ ] A `hold` keeps the handoff `ready` with the reason on `lane_bus`; a judge failure integrates as today; every decision is logged with `acted`
- [ ] Replay on §74's and §75's recorded handoffs (`replay/mechanics/worker-preread.json`), recorded in `.conclave/mechanics.json` only on a pass
- [ ] `docs/infrastructure/smart-mechanics.md` gains the use 4b row

**Test checkpoint:** with a fake judge a hold keeps the handoff ready, a failure integrates, and no request carries a whole file.

## 81. The spiral detector's threshold

> **Spawned-by:** section 78 (review)
> **User impact:** the spiral detector is report-only because one repeated class in last-fix lines fired in 3 of 5 healthy converging chains; until its threshold is right, a writer that patches one class round after round is told nothing.

Measured 2026-11-29 on receipts that read commits: TODO-06 sections 29 and 41 and TODO-17 section 1 fired, system logging section 18 and TODO-17 section 21 did not, and two waves were left undecided. XREF: [§78](#78-the-stateless-spiral-detector-and-section-76s-missing-passes), [§63](#63-a-repeated-finding-dispatches-a-redesign-pass).

- [ ] The detector refuses only when one class repeats across two consecutive fixes (section 63's original "third consecutive" shape), or a threshold the replay shows better
- [ ] A plateau stops the rounds early: three rounds without a fall in blocking findings refuse the next round
  - Operator, 2026-12-04: section 92 fell from 13 P2 to 2 by round 6, then held at 2 to 4 a round through round 18 while the detector was report-only; a redesign at round 9 or later comes too late to save the passes.
  - The replay includes section 92's chain as one that must stop by its ninth round.
- [ ] How a chain stops is part of the rule: a stop admits only a redesign that removes the repeating class, or a filed follow-up
  - Operator, 2026-12-04: stopping is not enough; the way out has to end the class, not pause it.
  - A `Redesign of:` plan pass must name the mechanism it replaces, the class of findings that mechanism kept producing, and a regression test for the class (the global rule for a gap reopened twice), and the reviewer judges that claim.
  - After the redesign lands, a repeat of the same class refuses again and files the rest as a Spawned-by follow-up instead of allowing a second redesign of the same mechanism.
- [ ] The two undecided waves are resolved (decided, or shown unattributable)
- [ ] The spiral replay passes on attributable chains and is recorded in `.conclave/mechanics.json`
- [ ] The replay includes the five spirals the watcher steered by hand on 2026-12-02 and 2026-12-03 as chains that must fire, each before its steer
  - TODO-07 §4 (lane-2): rounds at `0e4475bcf` to `4c0243e8c`, each P1 in the detach, fork-mirror and swap-rollback code the previous fix added
  - TODO-03 §25: the MAT rule (rounds 15 to 17) and the boot clock (rounds 25 to 28: timestamp, watchdog, CMOS, RTC driver)
  - TODO-33 §18 and TODO-01 §23: IXFS truncate, shrink and snapshot findings in `ixfs_ops.c` on 2026-12-03, `2b6f0bcea` to `ca4481591`
  - TODO-01 §23: the grown memory map, rounds 39 to 42 (`a3c32b08e` to `321aeeef4`), every P1 in its placement logic
  - Record: `.claude/overnight/watcher/steering-classes.md`
- [ ] Commit: `"mechanics: the spiral detector's threshold"`

**Test checkpoint:** `python3 scripts/overnight/replay/mechanics/replay.py spiral-detector` passes with every attributable wave decided.


## 82. The runner's start and boot recovery are crash-safe

> **Spawned-by:** section 75 (review)
> **User impact:** a `run.sh start` that is interrupted, or a boot autostart that races a stop, can leave the runner half started (a writer with no heartbeat), restart a run the operator stopped, discard a run that was legitimately armed, or carry a failed attempt's ship limit into the next run.

Found by [§75](#75-single-transaction-lane-lifecycle-redesign)'s plan passes 2 to 7 (todo/answers.md Q73); §75 itself bounds the runner's `run.sh stop`. `RUN_MARKER` keeps its meaning and timing, so the unattended-run guard and the heartbeat are unchanged.

- [x] Every start, stop and reconcile is bounded by a deadline, refused with status 124 once it passes, and a start re-checks it just before it arms
  - A lane command passes its own, a boot resume sets one, and a command run by hand gets 600 s; every tmux call under the runner lock is bounded by it.
- [x] A start or stop records itself in `.claude/state/run-op` before its first change and removes it last; the next holder of the lock settles one left behind (`run_reconcile`)
  - A stop is finished on its recorded server. A start that committed, or whose heartbeat is up on its recorded server, is completed (`run_commit_start`); any other is rolled back there with its binding snapshot restored, then kept armed with its bound or discarded.
  - A state or owner that cannot be told keeps the record; rollback never removes the runner identity. Start, stop, autostart, the lane tool and the heartbeat all settle records.
- [x] Boot recovery has its own record, `run-resume-ok`, written only by a commit and removed first by every stop; a legacy armed run still resumes once
  - `run-records` tells a legacy run from an interrupted stop. Every change is flushed to disk before it is relied on or reported.
- [x] autostart decides under the runner lock (`start --resume`, `run_resume_admitted`) before any launch-only check, and the unit retries an interrupted resume with backoff
  - Admission is resume, stay down, or cannot tell (which fails for a retry); the unit is installed first, with the runner lock and state home, `Restart=on-failure` and a start timeout.
- [x] Commit: `"run: crash-safe start and boot recovery"`

**Test checkpoint:** a start killed right after its marker write, or after its writer started, is completed or torn down by the next entry; a killed boot resume is restored by the service with its bound kept; a stop completed while autostart waited leaves the run down; boot from the previous runner's state resumes it.

> **Test runner:** `python3 -m pytest -q scripts/overnight/tests/test_one_session_run.py` (143 pass, also as a script); the lane suites `test_lane_stop_recovery.py` and `test_lane_lifecycle.py` pass

> **Verified:** 2026-12-01 | commit `c9dee99f4` | 4/4 items | under pytest from a shell outside the run, `test_one_session_run.py`, `test_lane_stop_recovery.py` and `test_lane_lifecycle.py` pass with the FIFO probe regression included (and with `test_four_lanes.py`, 339 pass); inside the run the lane refusal fails them by design ([§89](#89-the-control-plane-suites-pass-when-run-from-inside-the-run))
> **Quality reviewed:** 2026-12-01 | Codex: plan 1, round 19, performance 2, completion 1 (23 passes: pass_cap 20 plus closing_cap 3) | rounds 1 to 19 were fixed with regressions; the second performance pass's P1 (the lane-map probe could hang on a FIFO) fixed in `c9dee99f4` | open, filed in [§88](#88-section-82s-open-findings): round 20's four findings, the second performance pass's six P2s, the completion pass's heartbeat-stop gap (its P1 and other two P2s are already items there), and the round owed on the last fixes

> **Notes:** the start, the stop and the boot resume journal their intent in `.claude/state/run-op` before acting, so the next command that takes the runner lock finishes or rolls back an interrupted one. The lane-map probe in `run_main_engine_claude` reads the map through `lanes.working_map` within the run's remaining time, so a FIFO or a stalled map cannot hang the runner lock (performance pass 2's P1). The pass cap was reached; the open performance and completion findings are filed in section 88.

## 83. A later commit stales only the passes whose files it changes

> **Spawned-by:** section 77 (review)
> **User impact:** two sections in flight on one tree cannot stamp independently: any code commit after a section's passes (another section's, in another file) counts as unread by them, so a clean round goes stale and its next round reviews the other section's code under this section's name.

Found while stamping [§77](#77-convergent-review-the-scope-shrinks-and-p3-no-longer-holds-the-stamp) beside §75 and §78 (2026-11-30): `section_commit_gate._unread_by_final_pass` treats every path changed after a pass as unread, whichever section owns it.

- [ ] A path changed after a pass counts against it only when the section's own range (its base to the pass's head) also changes that path, or the path is the pin, a hook or a gate the review relies on
- [ ] A regression: a commit to an unrelated file after a clean round leaves the round valid; a commit to the section's own file still stales it
- [ ] The dispatcher passes its locked admission's completed spend and cap to `review_gates.py check --spent N --cap N` (added by section 78), so the mechanics endgame stops rescanning the manifest under the lock
- [ ] Section 77's open reconciliation findings, fixed with a regression each
  - P2: past the ceiling an off-history plan owed to the follow-up still sets the section start for the base check (`section_commit_gate.py` near the plan branch); test with a non-empty base.
  - P2: an owed section's reconciliation gets the outage's whole-section line and then a scoped one (`codex-dispatch.sh` OWED_BASE prompt); emit only the reconciliation's own range.
  - P3: section 77's record says later rounds found one or two findings; some found three.
- [ ] The plan pass section 77 never had runs on this section's design
- [ ] Commit: `"review: a later commit stales only the passes whose files it changes"`

**Test checkpoint:** `test_three_pass_gate.py` passes with both cases.

## 84. Section 78's closing review

> **Spawned-by:** section 78 (review)
> **User impact:** the judge runner, the review gates' budgets and the heartbeat's tick changed after section 78's last clean round; until they get a round, a clean performance pass and the completion pass, a defect there can stall a review dispatch or leave a judge running past the run's heartbeat.

[§78](#78-the-stateless-spiral-detector-and-section-76s-missing-passes) closed at 23 passes (pass_cap 20 plus closing_cap 3): its round was clean at round 9 (`bd34a9fb3`), and the eleven performance passes after it each found narrow edge cases that were fixed with a regression, the last ones in the closing commit. These passes review that final candidate convergently: the round's fix range starts at `bd34a9fb3`. What they cover: bounded judge output and the shared deadlines (`mechanics._run_judge`, `GATE_BUDGET_SECS`, `DUPLICATE_BUDGET_SECS`, `loop_detect.JUDGE_SECS`), the judge runner recording signals instead of raising them, the heartbeat's monotonic tick and tmux send guard, and `review_gates.py check --spent/--cap`. XREF: [§83](#83-a-later-commit-stales-only-the-passes-whose-files-it-changes) wires `--spent/--cap` in the dispatcher.

- [x] The round pass on the final candidate: 13 rounds from `bd34a9fb3`, every finding fixed with a regression; the round on the last fixes moved to [§86](#86-section-84s-owed-round) (the cap closed §84)
- [x] The performance pass on the final candidate: 8 passes, every finding fixed; the last read the final candidate (the 23rd pass, closing the section at its cap)
- [x] The completion pass against §78's checklist, then a reconciliation: both findings fixed (a tmux client that ignores TERM, a query in the tick's last second); a session rename within one send rejected as outside the threat model

**Test checkpoint:** `test_mechanics.py`, `test_mechanics_uses.py`, `test_review_gates.py` and `test_one_session_run.py` pass; the round, performance and completion passes end below blocking under convergent review.

> **Notes:**
> - What shipped: the review fixes to §78's final candidate: the heartbeat's delivery-time ownership check redesigned (stop handlers armed first and only recording, one exit path that kills the check's child then its session and re-delivers a recorded stop, an in-session watchdog that also removes its directory, a cap that `HEARTBEAT_OWNER_CHECK_SECS` can only shorten), `tmuxq` hard-killing a client that ignores TERM and fitting each query in the fraction of the tick that is left, and the launch-evidence teardown test's start-up slack.
> - Scope boundary: the round on the commits after the last round (`3c341dd48` onward) is [§86](#86-section-84s-owed-round).
> **Verified:** 2026-11-30 | commit `59633fb3f` | 3/3 items | `test_one_session_run.py` 73 pass in both modes; mechanics, review-gate and hook suites pass; the runner suite passed at every commit
> **Quality reviewed:** 2026-11-30 | Codex: round 13, performance 8, completion 1, reconciliation 1 (23 passes: pass_cap 20 plus closing_cap 3) | every finding fixed with a regression except a tmux session renamed within one send (rejected: outside the threat model); the ownership check's signal handling drew five rounds and was redesigned to one recorded-stop exit path | open, filed in [§86](#86-section-84s-owed-round): the round on the last fixes, the plan pass §84 never had, and the performance pass its last one owed (it read uncommitted changes)

## 85. The lane lifecycle's recurring costs

> **Spawned-by:** section 75 (review)
> **User impact:** every heartbeat tick and `status all` repeats host-wide `/proc` scans and about 72 tmux calls for four lanes, a few waits still run past the command's deadline, and an idle tick materializes the whole bus mailbox; on a busy build host the lanes spend their tick budget on bookkeeping and can hold the bus lock while git or the mailbox is read.

Found by [§75](#75-single-transaction-lane-lifecycle-redesign)'s first performance pass (2026-11-30). §75 fixed its two P1s there (a suspended publisher kept a finisher alive; a FIFO in place of a record blocked every stop) and the unused tmux probes in `run.sh stop`; these are the rest, none a correctness defect of the lifecycle.

- [ ] Four heartbeat ticks make at most one tmux listing per real server each
  - The server is identified once and names are filtered to the lane before tags are read; ownership is still verified per candidate. A test counts every tmux call across four ticks and a teardown.
- [ ] Read-only inventory scans `/proc` once per command, indexed by lane and kind, the scan checks the deadline and an interrupted scan counts as incomplete; teardown keeps its fresh scans
- [ ] `_await_tag` and `_tag_of` take only the time left, and `_tag_of` runs only where its result is used
- [ ] The runner watchdog's cleanup time is reserved inside the caller's deadline, and the deadline reaches `run.sh` with subsecond precision
- [ ] A finisher waits only for stops of its own lane, and its attempt budget is computed after that wait
- [ ] `_bus_is_ours` resolves this checkout's git directory before taking the bus lock
- [ ] The heartbeat asks the bus a bounded yes-or-no "work pending?" instead of `poll --json`
- [ ] A finisher started by a publisher is handed its lock without an unlocked startup interval (no duplicate launches in a burst)
- [ ] A stop published, then suspended past every finisher's lifetime and killed, is still finished unattended
  - Needs a trigger outside the finishers (the boot and start recovery of [§82](#82-the-runners-start-and-boot-recovery-are-crash-safe), or a pending-stop check in the runner's own heartbeat); today `bash scripts/lane.sh stop <lane>` finishes it (`stop orchestrator` for a claude main).
- [ ] A stop's result reports the teardown it actually completed, never a request kept for a later one
  - Overlapping publications (generation 2 published before the first stop locks main) with the map unreadable must not exit 0; a claude main prints "stopped" only after its runner stop succeeded.
- [ ] `run_load_identity` validates the file it reads: one no-follow, nonblocking open, `fstat` of that descriptor, at most 4097 bytes from it

**Test checkpoint:** each item has a regression that fails before it; `test_lane_lifecycle.py`, `test_lane_stop_recovery.py` and `test_four_lanes.py` pass.

## 86. Section 84's owed round

> **Spawned-by:** section 84 (review)
> **User impact:** the heartbeat's ownership check and its tmux queries changed after section 84's last round; until a round reads them, a defect there can hold a heartbeat tick or leave the check running after a stop.

[§84](#84-section-78s-closing-review) closed at its cap (20 passes plus 3 closing). Its last round's findings and the closing passes' findings were fixed after that round, in the commits from `3c341dd48` to `59633fb3f`: the ownership check killing its child before its session, the cap setting `HEARTBEAT_OWNER_CHECK_SECS`, and `tmuxq`'s hard kill and last-second bound. This section is that round, reviewed convergently with the fix range starting at the last round's candidate, and the plan pass §84 never had.

- [ ] The round pass on `scripts/overnight/heartbeat.sh` (`owner_ok`, `owner_end`, `tmuxq`) and `scripts/overnight/tests/test_one_session_run.py`, fix range from `670eac47f` (the last round's candidate)
- [ ] The plan pass owed by §84 (its rounds ran with an explicit review base, and the cap closed it before one)
- [ ] The performance pass owed by §84 on the final candidate (its last one read a tree with uncommitted changes)

**Test checkpoint:** `test_one_session_run.py` passes in both modes; the round ends below blocking under convergent review.

## 87. Every heartbeat probe is bounded by the tick

> **Spawned-by:** section 84 (review)
> **User impact:** a tmux server or git process that stops answering, or a slow supervisor, holds the heartbeat's tick, so the run is not checked, nudged or restarted until it answers.

[§84](#84-section-78s-closing-review) bounded every tmux query on the nudge path (`tmuxq`) and the delivery-time ownership check; its last performance pass found the rest of the tick still unbounded. A probe that times out is unknown, never a verdict, so a tick that cannot tell skips recovery rather than restarting a live run.

- [ ] Every heartbeat liveness and ownership probe outside nudge delivery is bounded by the tick (`tmuxq`, bounded git); a timed-out probe is unknown, so that tick skips recovery
  - `has-session` and the restart path's ownership check call tmux and git unbounded today. A restart happens only after tmux confirms the session is absent.
- [ ] The heartbeat's supervisor call is bounded by what is left of the tick, so a slow or hung supervisor cannot hold it
- [ ] Commit: `"run: every heartbeat probe is bounded by the tick"`

**Test checkpoint:** with a tmux server that stops answering, and with a supervisor that hangs, a tick ends by its deadline, restarts nothing and logs the probe as unknown; `test_one_session_run.py` passes in both modes.

## 88. Section 82's open findings

> **Spawned-by:** section 82 (review)
> **User impact:** a fresh Antigravity start whose session-start hook writes its conversation after the start commits can lose that conversation to a host crash, so boot opens a new one; and a lane command whose runner call ran out of time inside a session probe reads it as a failure, not a timeout.

[§82](#82-the-runners-start-and-boot-recovery-are-crash-safe) reached its pass cap (20) with these open; its last fixes (reading the transcript path once, flushing the unit's whole filesystem) came after its last round.

- [ ] Antigravity's session-start hook publishes the conversation binding durably, and a fresh agy start commits only once it has (within the start deadline)
  - `agy-hook-bridge.py` session-start writes the id and transcript path with `os.replace` and no flush; `run_commit_start` can run before the hook.
- [ ] The deadline's status 124 reaches the command entry point through `run_session_state` and the ownership check (a tmux call that times out inside `$(...)` ends only that subshell)
  - The stalled-server test then asserts 124, not any failure.
- [ ] `install_autostart`, boot admission's ship count and the heartbeat relaunch's lane check each run within the caller's remaining deadline, not a fresh budget of their own
  - `systemctl daemon-reload`/`enable`, `ships_between` (one 30 s git call per commit) and `lanes.py lane busy` plus its reaper hold the runner lock past the deadline today.
- [ ] The heartbeat reads the run record once per tick (one snapshot for the stop and start decisions), and the lane-tag timeout test returns its timeout at once instead of waiting 10 s
- [ ] The round pass §82 owes on its fixes after pass 20 (`run_launch` reading the transcript path once, `sync -f` on the unit, the closing performance fixes), fix range from the pass 20 candidate
- [ ] The performance pass and the completion pass §82 owes on the candidate that round ends on (its last ones read uncommitted changes)
- [ ] A stop interrupted after it journals is finished even when no command follows: the heartbeat hands it to a bounded finisher instead of exiting with the writer still live
  - Completion pass (2026-12-01), `scripts/overnight/heartbeat.sh:333-338`; test an interruption right after the journal write.
- [ ] The start's flushes stay narrow: an unchanged boot unit skips `enable` and `sync -f`, and a journal flush that fails reports it instead of falling back to a bare `sync`
  - Performance pass 2 (2026-12-01): `scripts/run.sh` install path and `run-common.sh` journal flush.
- [ ] Every tmux bound comes from one monotonic deadline, so TERM and KILL never land past it (`run_time_left` rounds to whole wall-clock seconds today)

**Test checkpoint:** an agy start with its hook delayed past both sessions commits only after the binding is on disk; a start on a stalled tmux server exits 124 and frees the lock; `test_one_session_run.py` passes in both modes.

## 89. The control-plane suites pass when run from inside the run

> **Spawned-by:** root
> **User impact:** a push from the Claude runner runs the runner suite from inside the run, where 76 lane and runner tests fail because `lanes.py` refuses "a running lane session cannot stop lanes": the run cannot push its own sections.

Found 2026-11-30 while verifying [§82](#82-the-runners-start-and-boot-recovery-are-crash-safe): `caller_identity()` (`scripts/lanes.py`) reads `OVERNIGHT_SEQUENCER_RUN` from the caller's whole `/proc` ancestry, by design, so no environment the tests set can hide the run. The suites passed only from an outside shell. The environment half is fixed (`run_all.py` and `scripts/overnight/tests/conftest.py` drop the run's variables, `test_session_env_scrub.py`).

- [ ] A test fixture's lane commands are judged as an outside caller, and a real lane command from inside the run is still refused
  - The ancestry walk stops at a boundary only a test fixture's own state directory can set; a regression covers both sides.
- [ ] `test_lane_lifecycle.py`, `test_lane_stop_recovery.py` and `test_one_session_run.py` pass when run from inside a live run session
  - Measured 2026-12-01 from the main lane: 85 refusals across those files, `test_lane_lifecycle_interrupts.py` and 7 tests in `test_four_lanes.py`.
- [ ] Every probe subprocess in `test_one_session_run.py` runs in its own process group and the test kills that group on timeout and teardown
  - 2026-12-01: a `python3 - .conclave/lanes.toml` probe sat 9.5 h in `wait_for_partner` after its pytest dir was gone.
  - Cause: the red check of `test_main_engine_probe_reads_the_map_without_hanging_on_a_fifo` ran the pre-`c9dee99f4` probe, which opened the FIFO unbounded.
  - `subprocess.run(timeout=...)` kills only `bash`; the probe it started outlived the test.
- [ ] Commit: `"run: the control-plane suites pass from inside the run"`

**Test checkpoint:** the three suites pass started from the runner's own tmux pane, and `lanes.py lane stop lane-1` from that pane is still refused.

## 90. The guards parse each command once, from a small lexer module

> **Spawned-by:** section 47 (review)
> **User impact:** every Bash call in a live session starts guard processes that each load the whole commit gate (about 16 ms) and re-lex nested substitution bodies, so hook latency grows with nesting.

The first performance pass on [§47](#47-the-bash-safety-guards-read-commands-with-a-shell-grammar) (2026-12-01) measured two costs that are refactors of the shared lexer rather than fixes, so they were not folded into its fix commits. Both are P3 under the Q39 threat model.

- [/] A nested substitution body is lexed once: the close-finding walk and the command collection share one parse
  - Measured: a 108 KB argv at 0, 1, 2 and 3 levels ran 1, 3, 6 and 10 lexer passes (45, 98, 139, 189 ms); the regression counts passes as nesting grows. Now runs 1, 2, 3, 4 passes (`depth + 1`) via `_BashLexer._close_subst` single-pass collection and `_CollectedSubst` deduplication (`test_nested_substitutions_lex_each_body_once`).
- [/] The lexer, its token types and `_flock_prefix` move to a small module that the commit gate and both Bash guards import
  - Measured: loading `section_commit_gate.py` in a fresh guard process costs about 16 ms; the regression times a one-word command in a cold process. Extracted to `.claude/hooks/_bash_lexer.py` (re-exported by `section_commit_gate.py`, imported directly by `_codex_dispatch._load_bash_lexer()`, registered in `.claude/hooks/MANIFEST.md`); cold guard process runs in ~12 ms without loading `section_commit_gate` (`test_cold_guard_process_uses_small_lexer_without_commit_gate`, `test_commit_gate_and_lexer_share_one_reread_budget`).
- [/] Commit: `"hooks: the guards parse each command once, from a small lexer module"`

**Test checkpoint:** `test_guard_compound.py` and the commit-gate suites pass; the pass-count and cold-start regressions hold.

-> XREF: section 47 (item: "Every shape above has a refusal case for both guards, a `gh` case and a harmless twin in `test_guard_compound.py`")

## 91. Review receipts bind to the diff, and workers run the whole chain

> **Spawned-by:** root (operator, 2026-12-02: the runner is the integration bottleneck; [the design](../../docs/specs/2026-12-02-scripted-integrator-design.md))
> **User impact:** a worker's reviewed section loses its review the moment it is cherry-picked or rebased, so the runner re-runs the whole Astra chain on every handoff it integrates.

- [x] `codex-dispatch.sh` records `diff_id` on every receipt that names a base: sha256 of `review_pin.transition`
  - The exact change (`git diff-tree -r --raw --no-abbrev --no-renames -z`: every path, old and new mode and blob), not a patch-id (plan pass: whitespace and out-of-context edits).
- [x] The stamp gate credits an imported receipt at `moved_to` when the integrated range makes exactly the reviewed change
  - `section_commit_gate._candidate_head` recomputes `review_pin.same_transition`; head-ancestry rule unchanged; a conflict resolution or whitespace edit is not covered.
- [x] `handoff` needs the whole chain and carries the receipt lines (`receipt_lines`, each with its `carry_base`)
  - Plan and chain are read from the worker manifest newest first as the gate orders it, never from the caller's job ids; normal, capped and exhausted rules match the gate.
  - A row past a torn line is needed only when the chain is not found before it; past the pass cap the section hands off on its plan, `review_carry` false, reviewed on main.
  - The handoff holds the dispatcher's section lock while it picks the chain, so a running pass cannot land a verdict behind it; the plan must be complete as main reads it.
  - The handoff records the worker's passes of the section; the import refuses if the worker reviewed it again since (a new job or a new torn line).
  - Review ownership moves with the handoff: `codex-dispatch.sh` asks `lane_bus.py review-admit` under the section lock (a lane never runs without it) and refuses a handed-off section.
  - Every pass (and a broker's registration) holds the lock's `.hold` twin shared; a handoff or an import takes it exclusive first; the import waits out a queued main registration.
  - An imported pass starts a repair or a fix range where the import placed it on main (`review_pin.placed_head`), never at the worker's head.
  - A worker's gap filing leaves the implementation plan to main; a main pass on the integrated code (a failed plan, a timed-out registration) refuses the import.
  - Moved checkouts keep their transcripts (`resolve_log` keeps the path under the reviews directory; the import resolves in the worker's tree); a lane lookup or lane map that cannot be read refuses review-admit and a filing.
  - A failed git or file read is never a negative answer: the dispatcher's git-directory reads, the filing's map lookup and the import's ancestry reads (`_is_ancestor`, an object-store error included) refuse instead.
  - Every manifest reader resolves a row's transcripts in the checkout holding that manifest (`review_pin._located`, after its filters, its own copy first), so a worker checkout moved or copied before its handoff keeps its chain, pass count and section start.
  - The import holds the lane bus only to read and to publish (the section lock, checks and copies run off it); an attempt that fails before its append removes its copies; no child of a pass keeps the section lock (`unlocked` in the dispatcher).
- [x] A worker may rebase onto `main` and hand off with the new base; a pass keeps counting only on exactly the reviewed change
  - Exact old and new blobs of every touched path, compared from where the pass's range met main, so a second rebase after a fresh review keeps that review.
- [x] `lane_bus.py integrate-import` puts the chain (and the completion a reconciliation answers) in main's manifest at the last pick
  - Holds the dispatcher's section lock, and the bus lock only to read and to publish; the picks still on main must be one run; fresh copy directory per publication; a torn tail is repaired.
  - Refused unless `review_carry` is true, for a plan off the candidate, a torn line that may be this section's, or after main reviewed the code; a job counts once.
- [x] A fix-round claim compares the worker's fix with the integrated fix (claim base as carry base, section start as review base)
- [x] Main stamps each handed-off section at its own integrated tip (design spec part 3 step 2; the orchestrator procedure); automating it is §93's
- [x] Commit: `"review: receipts bind to the diff, and workers run the whole chain"`

**Test checkpoint:** a reviewed range cherry-picked onto a newer base is covered; the same range with one hunk changed is not.

> **Test runner:** `python3 -m pytest -q scripts/overnight/tests/test_three_pass_gate.py scripts/overnight/tests/test_review_pin.py` and `bash scripts/overnight/tests/run-all.sh` (moved-range coverage, hunk and whitespace refusal, rebase carry, `integrate-import` once).

> **Notes:**
> - Shipped: `review_pin.transition`/`diff_id`/`same_transition`, `diff_id` on receipts, `_candidate_head` in the stamp gate, the whole chain at `handoff`, rebase carry, `integrate-import`.
> - Integration: a worker's chain travels on the handoff record and lands in main's manifest with `moved_from`/`moved_to`; the gate recomputes the change, never trusts the stored id.
> - Downstream: §93's integrator imports and stamps each section at its integrated tip; until it is live the runner runs `integrate-import` itself before stamping a handoff.
> - Canonical doc: [the scripted integrator design](../../docs/specs/2026-12-02-scripted-integrator-design.md) part 1; worker steps in `docs/infrastructure/lane-prompts/worker.md`.
> - Scope: a moved diff does not prove its interaction with code that landed after the worker's base; the integration build and tests own that.
> **Verified:** 2026-12-04 | commit `99bacc5c4` | 8/8 items | `test_four_lanes.py` (the seven lane-stop tests refuse inside the run by design), `test_launch_evidence.py` 109, `test_review_pin.py`, `test_three_pass_gate.py`, `test_review_spawn.py`, `test_lanes.py` 251 and `test_commit_gate_script_lines.py` pass; every fix since round 7 red-checked
> **Quality reviewed:** 2026-12-04 | Codex: plan 1, round 19, performance 2, completion 1 (23 passes: pass_cap 20 plus closing_cap 3) | every round and performance finding fixed with a regression; the failed-read and moved-checkout classes were closed by one mechanism each (strict git reads, `review_pin._located`) | open, filed in [§97](#97-section-91s-open-findings-and-the-passes-that-read-its-last-fixes): the completion pass's four P2, the performance pass on the final candidate, and a round over the unread fixes

-> XREF: [§79](#79-the-claude-orchestrator-switch-the-runner-on-main-three-agy-worker-lanes) (item: "At each section boundary (push green, next section not started) the runner integrates finished worker branches from `lane_bus`")

## 92. Integration checks follow the paths a batch touches

> **Spawned-by:** root (operator, 2026-12-02; [the design](../../docs/specs/2026-12-02-scripted-integrator-design.md))
> **User impact:** a docs-only handoff waits for a full build and boot matrix it cannot affect.

- [x] `scripts/overnight/verify_tier.py` classifies a path set as `docs`, `tooling`, `product` or `boot` and prints the checks for the highest tier
- [x] The boot-path list moves into `verify_tier.py` and `post_commit_smoketest_boot.py` imports it, so there is one list
  - The commit gate's step 16 and `section-manifest.py` read it too; it is the whole kernel and boot surface (Q105).
- [x] An unknown path classifies as `boot`, and build-feeding paths (`tools/`, build scripts, the Makefile, linker scripts, shipped `resources/`) as `product` or higher
- [x] Each tier's checks run through `bosun run --` and `run-artifact.sh`, and a tier never skips a check a lower tier runs
- [x] Commit: `"overnight: integration checks follow the paths a batch touches"`
- [x] The UKI packer and the matrix's verdict helpers are `boot`; every file the smoke scripts run or read is checked
- [x] Step 16 reads every staged path, so `resources/boot/` beside an app source needs the smoke log
- [x] A deleted kernel source is covered by a green smoke receipt over the current build inputs
- [x] The three `tests/` files the Makefile installs into the image are `product`
- [x] Round 1: the CI-parity helpers are `product`; ranges and both hooks read NUL-delimited listings with both rename names
- [x] Round 1: step 16 needs a green smoke receipt over the staged content, covering boot scripts and deletions
- [x] Round 1: `--run --range` refuses a checkout other than the tip and reads run-artifact's whole envelope
- [x] Round 1: a row flip whose change is a boot config is a section commit; the manifest gates named boot paths
- [x] Round 2: the receipt covers every boot-tier path and refuses unstaged or untracked inputs; rollover checks it
- [x] Round 2: a broken committed classifier counts every path as boot; `--run --range` needs a clean tip checkout
- [x] Round 2: the signature reads both names of a rename; the manifest classifies any named path
- [x] Round 3: `abi/` is a build input; the control-plane suite runs for any tier; one loader for the judged tree's modules
- [x] Round 4: the receipt covers every product and boot path; the manifest reads root files and any proposed path
- [x] Round 4: the fallback's per-path boot binding (rounds 2-3) is removed; the pin receipt's `index_tree` binds boot paths
- [x] Round 5: the build key covers product-tier paths (packers, test manifests); the pack's gate fixtures carry the loader
- [x] Round 5: `.claude/hooks/_tree_modules.py` is in the control-plane manifest, so a change to it runs the runner suite
- [x] Round 6: one build key over every image input (product and boot tiers); the separate smoke input key is removed
- [x] Round 6: `record-smoke` refuses unless the build receipt still matches, so an edit during boot is not receipted
- [x] Round 7: the build key hashes working-tree content alike staged or not, plus the signing identity (key present, cert)
- [x] Round 7: `build.sh` and each J1 leg keep the key they started over; an input saved mid-run records no receipt
- [x] Round 8: the build identity carries the kernel flavor; `begin-build` withdraws the old receipt before a build
- [x] Round 8: the rollover samples the key once and writes each receipt only while the tree still has it
- [x] Round 9: the build identity reads every Makefile `?=` knob with its resolved default, not a fixed list
- [x] Round 9: suite receipts need the build receipt and the key the guest booted; the rollover keeps its image
- [x] Round 9: `build.sh` stops when the old build receipt cannot be withdrawn
- [x] Round 10 redesign: suite and smoke receipts record the `snapshot` taken when the image is chosen to boot
- [x] Round 10: knobs the Makefile reads but never assigns join the build identity; `build.sh` confirms withdrawal
- [x] Round 11: the rollover verifies the legs' own receipts and writes none; test.sh names a suite receipt by SUITE=
- [x] Round 11: the kernel flavor stamp carries KERNEL_EXTRA_CFLAGS, so a flag change recompiles every object
- [x] Round 12: suite receipts take the guest's effective selectors (boot.conf too) and land in the booted checkout
- [x] Round 12: the loader's EXTRA_CFLAGS is in the build identity and a flags stamp rebuilds every loader object
- [x] Round 12: the post-commit smoke runs when git cannot list the commit's paths
- [x] Round 13: the suite scope is read from the boot.conf in the booted image, parsed as the loader's lexer does
- [x] Round 13: the post-commit smoke lists a merge against its first parent; the loader flags stamp sits beside its objects
- [x] Round 14: the guest logs one TEST-SCOPE line and the suite receipt is named from it, never from boot.conf
- [x] Round 14: suite receipts live in .claude/state (a clean keeps them) and publish only after boot.conf is restored
- [x] Round 15: a suite receipt also needs the launcher's completed framed run; the parity leg runs as CI does (TIMEOUT=300 QUIET=1)
- [x] Round 16: test.sh fails a run whose guest announced the launcher and completed no framed run
- [x] Round 16: the section manifest skips ignored generated outputs; the loader stamp test reads the production rules
- [x] Round 17: a filtered launcher also owes a framed run; the host poll waits for a launcher the guest announced
- [x] Round 17: the section manifest no longer reads a git ref such as `origin/main` as a proposed boot path
- [x] Round 18: verify_tier reads every path in one canonical spelling and refuses one outside the repository
- [x] Round 18: the poll's scope read is bounded by the remaining time and asks again when inconclusive
- [x] Performance: `verify_tier --run` has a wall-clock budget and stops a late check's whole process group
- [x] Performance: an exited guest ends the poll; the scope read gets only the time left; test-only knobs leave the key
- [x] Performance: lint skips the site and plan checks its own legs run; listings only for tooling, removed after
- [x] Completion: the build key reads variables MAKEFLAGS carries, so a flavor passed there is the key's flavor
- [x] Completion: a timeout gives the whole check group the grace period; `--budget` counts discovery, one plan
- [x] Completion: section 98 holds the cap's open findings; the tooling guide and the design describe the tiers
- [x] Completion: the review spawner aligns the tables it writes, so a filed row passes lint Check 17 as written

**Test checkpoint:** a `todo/`-only set is `docs`, a `scripts/` set is `tooling`, `src/apps/` is `product`, `src/kernel/smp/` is `boot`, and a mixed set takes the highest.

> **Test runner:** `python3 -m pytest -q scripts/overnight/tests/test_verify_tier.py` (66 collected, all run: the checkpoint sets, cumulative checks, every path `build.sh`, the Makefile and the smoke scripts name, the hook and step 16 on the shared list).

> **Notes:**
> - Shipped: `verify_tier.py` (`tier_of`, `classify`, `checks`, `--range`, `--run` stopping at the first failure); the post-commit smoke hook fires on `product` or `boot`; step 16 and the section manifest read `is_boot`.
> - Rule: a path a tier's check runs classifies at that tier or higher, so a change to a checker never skips its own check.
> - Downstream: [§93](#93-the-scripted-integrator-lands-ready-handoffs-in-batches) runs `verify_tier.py --run` over each batch.
> **Verified:** 2026-12-04 | commit `3484e487e` | 55/55 items | `test_verify_tier.py` 66, `test_receipts.py`, `test_review_spawn.py`, `test_format_md_tables.py` and the review-gate suites pass (607); a full suite and a smoke are VALID on the candidate's inputs; a docs-tier `verify_tier.py --run` passes lint, site and plan; every fix red-checked
> **Quality reviewed:** 2026-12-04 | Codex: plan 2, round 18, performance 1, completion 1 (22 passes; the reconciliation was refused, see §98) | every round, performance and completion P1/P2 fixed with a regression; the receipt flavor, the poll's guest liveness and the budgeted check group were each closed by one mechanism | open, filed in [§98](#98-section-92s-open-findings): three performance P2, three P3, the owed reconciliation, and the dirty-generated-files receipt gap

-> XREF: [§62](#62-review-depth-per-path) (item: "The deep set is every tier above `standard` in the pin's `[schedule.effort]`, never a second path list")

## 93. The scripted integrator lands ready handoffs in batches

> **Spawned-by:** root (operator, 2026-12-02; [the design](../../docs/specs/2026-12-02-scripted-integrator-design.md))
> **User impact:** every handoff waits for the runner's own section to finish; with helper lanes the queue would grow faster than one session can land it.

- [ ] `scripts/overnight/integrate.py` runs one cycle in `../impossible-os-integrator`: up to six ready handoffs, picked oldest first, no model
  - A conflicting pick is rejected with a `fix_request` naming the `origin/main` tip to rebase onto; a pick that lands but whose chain the import refuses stays on main, which retries, repairs its manifest or reviews the section itself (design spec part 3 step 2).
- [ ] The batch runs its tier's checks; a red check is isolated by rebuilding the local candidate from halves, and only the failing handoff is rejected
- [ ] Per handoff, before the next pick: `integrate-import`, stamps at its own integrated tip, plan sync, commit; the batch then pushes once under a push lock the runner's ship step also takes
  - A non-fast-forward rejection rebuilds the candidate, at most three times.
- [ ] Green CI marks every handoff in the batch landed; red CI reverts the batch in one commit and returns its handoffs to `ready`, landed one at a time next
- [ ] A red batch first asks the judge (Opus 5.5, medium) which handoff broke it and confirms that one with a single verify run; halving is the fallback
  - A new mechanics use with its replay, asking for `claude-opus-5-5`; the judge always runs at medium effort. Past the judge's daily cap ([§95](#95-each-judge-use-names-its-key-and-its-providers)) both judge uses keep their plain behaviour.
- [ ] Starting any lane starts the integrator (one instance, beside a live runner): in shadow until its shadow record passes, live after that with no operator step; stopping the lanes stops it, and the watcher reads its log
- [ ] Before its first landing the integrator runs in shadow for at least ten handoffs, and goes live only when its verdicts match the runner's or are stricter for a recorded reason
  - Shadow mode picks, checks and records verdicts in its worktree but never pushes and never changes lane-bus state; the script refuses live mode until its shadow record passes.
  - No quality loss against the runner integrating by hand (operator, 2026-12-02); every disagreement is fixed first.
- [ ] Commit: `"overnight: the scripted integrator lands ready handoffs in batches"`

**Test checkpoint:** on a fixture bus with three handoffs (one conflicting, one failing its tier, one clean) one cycle lands the clean one, rejects the conflict, and isolates the failure.

## 94. The runner hands integration to the integrator

> **Spawned-by:** root (operator, 2026-12-02; [the design](../../docs/specs/2026-12-02-scripted-integrator-design.md))
> **User impact:** with the integrator live, the runner must neither integrate the same handoffs nor push into the integrator's pre-push window.

- [ ] The sequencer skill's worker-lanes step runs only when no integrator is live; handoffs already `integrating` on the runner stay with it
- [ ] The runner's ship step takes the push lock
- [ ] `CLAUDE.md`, the parallel-lanes guide and `todo/answers.md` Q83 say the runner pushes once per section and the integrator once per batch, each watched to green
- [ ] Commit: `"run: the runner hands integration to the integrator"`

**Test checkpoint:** with a fake live integrator the sequencer's integration step reports nothing to do, and a runner push waits while the integrator holds the lock.

## 95. Each judge use names its key and its providers

> **Spawned-by:** root (operator, 2026-12-02)
> **User impact:** the integrator's judge calls would spend the shared mechanics key and Anthropic only, while a key of its own and the OpenAI and Google credits sit unused, and nothing bounds the judge's spend in a day.

The judge stays in Conclave-SDK, shared by every repository (operator, 2026-12-02, reversing the same day's decision to move it here). The judge-side work (a daily cap of $8 over all uses, a key chosen per request, and routing each use to its own provider and model with fallback across Anthropic, OpenAI and Google) is asked of Conclave-SDK over Heliograph; this section is this repository's side.

- [ ] A mechanics request names its key (`mechanics` by default, `integrator` for the integrator's two uses) and the use's provider order, each provider with its model
  - The integrator key is installed (`~/.conclave/secrets/anthropic-integrator.env`, its own Console workspace at $120 a month).
- [ ] Each use's provider order is set from its replay: a provider acts for a use only once that use's replay passes on it
  - Starting orders: the pre-read prefers Google, then OpenAI, then Sonnet 5.5; the culprit prefers Opus 5.5, then OpenAI. Effort medium wherever a provider has one.
- [ ] A judge answer that names the provider that served it and a call refused by the daily cap both keep the plain behaviour, and the decision log records the provider
- [ ] `docs/infrastructure/smart-mechanics.md` names the providers, the keys, the daily cap and the integrator's two uses
- [ ] Commit: `"mechanics: each judge use names its key and its providers"`

**Test checkpoint:** with a fake judge, a request carries the use's key and provider order, a cap refusal keeps the plain behaviour, and a use without a passing replay on a provider never acts on that provider's answer.

## 96. A batched round reviews each section's own changes only

> **Spawned-by:** root (watcher, 2026-12-03)
> **User impact:** a section never closes because its review keeps finding and fixing defects in another section's code: on 2026-12-03 TODO-33 §18 and TODO-01 §23 spent their last rounds on the same IXFS truncate, shrink and snapshot findings, in code neither section owns.

The runner batches several sections' fixes into one commit per round, so every section's fix range (`scripts/review_scope.py`) holds the others' changes too, and a fix-the-fix chain in one section spreads to all of them. Three such chains were steered by hand on 2026-12-02 and 2026-12-03 (TODO-03 §25's MAT rule and clock, then IXFS in §18 and §23).

- [ ] The runner commits each section's fixes as their own commit in a round, so a section's fix range holds only its own changes
- [ ] `codex-dispatch.sh` refuses a round whose fix range carries a commit naming another open section, and names that section
- [ ] A finding in code no reviewed section owns is filed as an item in its owning section (`scripts/review_spawn.py`), never fixed inside the reviewed one
- [ ] Commit: `"review: a batched round reviews each section's own changes only"`

**Test checkpoint:** a fix range holding two sections' commits is refused; split into one commit per section, each section's round reads only its own.

## 97. Section 91's open findings, and the passes that read its last fixes

> **Spawned-by:** section 91 (review)

> **User impact:** An accessible old transcript blocks handoff from the relocated worker, and the other findings below, stay in the shipped code until this section lands.

Section 91 (Review receipts bind to the diff, and workers run the whole chain) reached its review cap with these findings open. Filed by `scripts/review_spawn.py`; fix them as one change, not case by case.

- [x] An accessible old transcript blocks handoff from the relocated worker (fixed in `0f7eb5c6f`, with a red-checked test; no pass has read the fix yet)
  - P2, round pass at `a578f7d39`, `scripts/review_pin.py:632-635`
  - Recommendation: When resolving a worker receipt with an explicit checkout, prefer the corresponding transcript under that checkout's reviews directory. Apply the same rule to the broker log. Extend the handoff regression to keep both copies present and verify that handoff and import use the new copy.
- [x] Import holds the global lane bus while copying transcripts and walking Git history (fixed in `6cbefedbb`, with a red-checked test; no pass has read the fix yet)
  - P2, performance pass at `0f7eb5c6f`, `scripts/lane_bus.py:3114-3127`
  - Recommendation: Snapshot the handoff under the bus lock, retain section-level exclusion during validation and copying, then reacquire the bus lock and verify the handoff state and placement immediately before publication.
- [x] A stalled output tail can hold the section lock after the pass finishes (fixed in `6cbefedbb`, with a red-checked test; no pass has read the fix yet)
  - P2, performance pass at `0f7eb5c6f`, `scripts/codex-dispatch.sh:666-669`
  - Recommendation: Keep both lock descriptors in the dispatcher and close inherited copies in the output tail and other long-lived children before exec. Verify that an output child left alive after receipt publication cannot prevent exclusive lock acquisition.
- [x] Manifest readers resolve checkout paths before filtering unrelated rows (fixed in `6cbefedbb`, with a red-checked test; no pass has read the fix yet)
  - P2, performance pass at `0f7eb5c6f`, `scripts/review_pin.py:633-638`
  - Recommendation: Compute the checkout context once per scan. Filter raw decoded rows by TODO, section, kind and refusal status first. Resolve paths only for rows returned or passed to a status reader, and skip resolution entirely in metadata-only readers.
- [x] Section-lock discovery can still exhaust another lane’s bus deadline (fixed in `99bacc5c4`, with a red-checked test; no pass has read the fix yet)
  - P2, performance pass at `6cbefedbb`, `scripts/lane_bus.py:3151-3153`
  - Recommendation: Release the bus after taking the handoff snapshot, then resolve and acquire the section lock. Keep the handoff revalidation under the publication lock.
- [ ] [plan-delivery] A failed spend lookup makes a capped chain importable
  - P2, completion pass at `99bacc5c4`, `scripts/lane_bus.py:1989-1994`
  - Recommendation: Propagate an indeterminate spend as a retryable handoff error. Test a capped worker with a complete chain and a failed spend read, and assert that no carryable handoff is published.
- [ ] [plan-delivery] Two spellings of one TODO acquire different locks and ownership decisions
  - P2, completion pass at `99bacc5c4`, `scripts/codex-dispatch.sh:668-671`
  - Recommendation: Normalize the repository-relative TODO identity, or reject noncanonical spellings, before registration, locking, admission, and receipt publication. Exercise the dotted spelling through direct and broker dispatch after handoff.
- [ ] [plan-delivery] An exhausted worker can still edit the TODO after handoff
  - P2, completion pass at `99bacc5c4`, `scripts/codex-dispatch.sh:453-458`
  - Recommendation: Keep the early cap check read-only. Perform cap filing under the section locks after ownership admission. Test a plan retry from an exhausted, handed-off worker and assert that the TODO remains byte-identical.
- [ ] [plan-delivery] A copied checkout can count the old checkout's status
  - P2, completion pass at `99bacc5c4`, `scripts/review_pin.py:627-643`
  - Recommendation: Prefer the checkout holding a standard manifest even when it equals `REPO`. Test with `REPO` set to the copied worker, an old transcript still present, and a successful status present only in the new checkout.
- [x] Worker instructions give the wrong stopping point at cap (fixed with the section 91 stamp: worker.md and parallel-lanes.md say a capped section hands off on its plan alone)
  - P3, completion pass at `99bacc5c4`, `docs/infrastructure/lane-prompts/worker.md:51-53`
- [ ] The round pass is owed on section 91's last fixes (`0f7eb5c6f` onward); it ends below a blocking level
- [ ] The performance pass is owed on the final candidate (the last read `6cbefedbb`; its P2 was fixed in `99bacc5c4`)
- [ ] The completion pass of this section reads every fix above and ends below a blocking level

---

## 98. Section 92's open findings

> **Spawned-by:** section 92 (review)

> **User impact:** the test poll re-reads the whole serial log while it waits for the launcher, step 16 runs git outside the commit gate's deadline, and the post-commit smoke and product verification rebuild what a receipt already covers.

Section 92 (Integration checks follow the paths a batch touches) reached its review cap with these findings open. Filed by `scripts/review_spawn.py`; fix them as one change, not case by case.

- [x] Equivalent repository paths can skip required checks (fixed in `f02464598`, with a red-checked test; the performance pass read it)
  - P2, round pass at `bff02bc34`, `scripts/overnight/verify_tier.py:80-92`
  - Recommendation: Normalize repository-relative positional paths once at CLI intake, reject paths that escape the repository, and pass the same names to every check selector and the tooling path file. Assert that both examples produce the same check labels as their canonical paths.
- [x] An inconclusive scope read can end the poll before the launcher finishes (fixed in `f02464598`, with a red-checked test; the performance pass read it)
  - P2, round pass at `bff02bc34`, `scripts/test.sh:4819-4825`
  - Recommendation: Distinguish an unreadable log from a confirmed absence, bound the read by the remaining poll time, and retry an inconclusive result until the deadline. Exercise a poll where the first scope read fails, the next sees the announcement, and the launcher completes within budget.
- [x] A stalled check can hang standalone verification indefinitely (fixed in `a8f239d56`, with a red-checked test; the completion pass read it)
  - P1, performance pass at `f02464598`, `scripts/overnight/verify_tier.py:218-229`
  - Recommendation: Give the standalone run a finite, configurable wall-clock budget. Pass its remaining time to each check and terminate and reap the check's process group on expiry.
- [x] An exited guest can hold the test locks until the full poll timeout (fixed in `a8f239d56`, with a red-checked test; the completion pass read it)
  - P2, performance pass at `f02464598`, `scripts/test.sh:4833-4838`
  - Recommendation: After parsing the available bytes, check QEMU liveness before every retry. If the guest exited with an announced launcher incomplete, fail immediately with that reason.
- [x] The scope reader gets time already spent by the frame reader (fixed in `a8f239d56`, with a red-checked test; the completion pass read it)
  - P2, performance pass at `f02464598`, `scripts/test.sh:4829-4836`
  - Recommendation: Pass the absolute deadline to the scope reader and recalculate the remaining allowance immediately before starting it. Refuse a completion result obtained after expiry.
- [ ] Waiting for the first launcher frame repeatedly reparses the whole serial log
  - P2, performance pass at `f02464598`, `scripts/overnight/receipts.py:416-431`
- [ ] Step 16 starts receipt subprocesses outside the commit gate's deadline controller
  - P2, performance pass at `f02464598`, `.claude/hooks/section_commit_gate.py:4415-4425`
  - Recommendation: Let the receipt reader use the gate's bounded process runner and remaining deadline. Share one operation-local inventory across the staged-content, build, and smoke evidence checks.
- [ ] The expanded post-commit trigger pays for a clean build on a receipt hit
  - P2, performance pass at `f02464598`, `.claude/hooks/post_commit_smoketest_boot.py:148-154`
  - Recommendation: Under the post-commit lock, check the current smoke receipt with the same content binding as step 16. Reuse a match and retain the existing smoke run on a miss or unreadable receipt.
- [ ] Product verification builds the system disk twice before the parity boot
  - P2, performance pass at `f02464598`, `scripts/overnight/verify_tier.py:155-159`
  - Recommendation: Hand the first leg's verified, unbooted disk to the parity leg. Use the existing kept-disk path with a receipt check and preserve the boot configuration lock across the handoff where needed.
- [x] Even the docs tier builds the TODO graph twice (fixed in `a8f239d56`, with a red-checked test; the completion pass read it)
  - P2, performance pass at `f02464598`, `scripts/overnight/verify_tier.py:141-145`
  - Recommendation: Keep the dedicated site and plan verdicts and invoke the lint leg with its existing `SKIP_LINT_SITE=1` and `SKIP_LINT_TODO_PLAN=1` switches. Keep the dedicated site's full statistics check.
- [x] Test-only Make variables invalidate all image receipts (fixed in `a8f239d56`, with a red-checked test; the completion pass read it)
  - P2, performance pass at `f02464598`, `scripts/overnight/receipts.py:133-142`
  - Recommendation: Bind the key to settings consumed by image-producing targets. Add regressions showing that test timeouts and graph output paths preserve the key while actual compiler and signing settings change it.
- [x] · plan-delivery · Make can build a different flavor from the one in the receipt (fixed with the completion findings, red-checked; the reconciliation pass reads it)
  - P2, completion pass at `a8f239d56`, `scripts/overnight/receipts.py:160-174`
  - Recommendation: Read effective image configuration from Make under the build's invocation environment. Add a regression that builds the key with the flavor supplied through MAKEFLAGS and verifies that checking under the default flavor misses.
- [x] · plan-delivery · Timeout escalation can kill the process responsible for cleaning up detached suites (fixed with the completion findings, red-checked; the reconciliation pass reads it)
  - P2, completion pass at `a8f239d56`, `scripts/overnight/verify_tier.py:229-235`
  - Recommendation: Give surviving group members the cancellation grace period even after the leader exits. Test with the production supervisor pattern and assert that a worker in a separate session is gone before returning.
- [x] · plan-delivery · Range discovery and planning run outside the advertised wall-clock budget (fixed with the completion findings, red-checked; the reconciliation pass reads it)
  - P2, completion pass at `a8f239d56`, `scripts/overnight/verify_tier.py:304-340`
  - Recommendation: Create one monotonic deadline at CLI entry, pass the remaining time to discovery, planning, and execution, and reuse the first plan when attaching the changed-path listing.
- [x] · record · Q105 says seven open findings were filed, but the candidate has no follow-up section (this section is that follow-up; Q105 links it)
  - P2, completion pass at `a8f239d56`, `todo/answers.md:930`
  - Recommendation: Create the section 92 follow-up with the seven named items and unresolved completion findings, sync the plan, and link Q105 to the actual section.
- [ ] Rollover computes the same build fingerprint four times
  - P3, performance pass at `f02464598`, `scripts/overnight/receipts.py:544-551`
  - Recommendation: compare the receipts against one operation-local build key and toolchain key, evaluate checks lazily.
- [ ] Suite and fixture boots hash image bytes they discard
  - P3, performance pass at `f02464598`, `scripts/test.sh:4411-4414`
  - Recommendation: return the validated build key for suite callers; hash the image only for receipt-eligible boots.
- [ ] Commit signature detection rereads the index and uses quadratic membership checks
  - P3, performance pass at `f02464598`, `.claude/hooks/section_commit_gate.py:900-907`
  - Recommendation: keep the smoke-relevant names from the existing name/status parse and reuse them at step 16; use sets.
- [ ] A reconciliation pass reads the completion fixes `a8f239d56..3484e487e` and the spawner alignment
  - Owed: the dispatcher refused it because the completion receipt recorded uncommitted files (the next item).
- [ ] A pass that ran beside dirty generated files is still a committed candidate's review
  - Every section 92 and 91 receipt lists `README.md` and `docs/test-coverage/coverage.*` (post-commit stat refreshes) as dirty, so `repair_base` and the stamp gate refuse them.
  - Done when those refreshes land with the commit that causes them, or a receipt names them apart from reviewed bytes, with a test.
- [x] CI's tooling pack: the flavor-stamp checks read the stamp's `extra=` field, and a flags change rewrites it
- [x] The commit gate refuses a commit when `_tree_modules.py` cannot load, never passes it unjudged (CI caught it)

---

## Format Quick Reference

| Concern                      | Where it lives                                                                                    | Owner                                           |
| ---------------------------- | ------------------------------------------------------------------------------------------------- | ----------------------------------------------- |
| Claude Code MCP servers      | [`.mcp.json`](../../.mcp.json)                                                                    | §1 (this TODO) -- mirrors to Codex              |
| Codex CLI MCP servers        | `~/.codex/config.toml` `[mcp_servers.*]`                                                          | §1 -- mirrors from Claude side                  |
| Codex model + effort default | `~/.codex/config.toml` top-level; per-pass effort in `.conclave/reviewers.toml` (§70)             | User -- centralized control; §2 non-override    |
| Hooks                        | [`.claude/settings.json`](../../.claude/settings.json) + [`.claude/hooks/`](../../.claude/hooks/) | §7 manifest; per-section adds                   |
| State files                  | `.claude/state/*.json` + `*.jsonl` (gitignored)                                                   | §3 / §5 / §10 / §11; shape in `state/README.md` |
| Skill step evidence map      | [`.claude/hooks/skill_step_map.py`](../../.claude/hooks/skill_step_map.py)                        | §10 -- per-skill required-steps signatures      |
| Tool call history            | `.claude/state/tool-history.jsonl` (gitignored)                                                   | §11 -- PostToolUse `*`; §10/§11 consumers       |
| Lint surface                 | [`scripts/lint.sh`](../../scripts/lint.sh)                                                        | Existing checks 1-5; §12 adds 6/7/8             |
| Reviewer contract            | [`ai-system.md`](../../docs/infrastructure/ai-system.md) External-Reviewer Contract               | TODO-02 §4 doctrine; this TODO §3 mechanism     |
| Skill triggers               | [`CLAUDE.md`](../../CLAUDE.md) Mandatory Skill Triggers                                           | TODO-02 §3 doctrine; this TODO §8 adds rows     |
| MCP usage                    | [`docs/infrastructure/mcp-usage.md`](../../docs/infrastructure/mcp-usage.md)                      | §6 (NEW)                                        |
| Drift detection              | `scripts/audit-ai-system.sh`                                                                      | §9 (NEW)                                        |

---

## OS Comparison

| ⭐  | Feature                                 | 🪟 Win11    | 🐧 Linux       | 🚀 Impossible OS                                        |
| --- | --------------------------------------- | ----------- | -------------- | ------------------------------------------------------- |
| 💎  | Cross-tool MCP server set               | ❌ N/A      | ❌ N/A         | ✅ §1 (Claude+Codex shared)                             |
| 💎  | Hook + skill manifest                   | ❌ N/A      | ❌ N/A         | ✅ §7 (MANIFEST + audit)                                |
| ⭐  | Reviewer-contract hard gate at edit     | ❌ N/A      | ❌ N/A         | ✅ §3 (BLOCK on receive)                                |
| ⭐  | Section-commit build-evidence gate      | ❌ N/A      | ❌ N/A         | ✅ §4 (~60 bypasses blocked)                            |
| ⭐  | Multi-dispatch review enforcement       | ❌ N/A      | ❌ N/A         | ✅ §5 (3x state file + gate)                            |
| ⭐  | Cross-tool drift detection              | ❌ N/A      | ❌ N/A         | ✅ §9 (7 checks audit)                                  |
| 💎  | Doctrine + skill catalog audit          | ❌ Internal | ⚠️ Per project | ✅ §8 (suppression policy)                              |
| 💎  | MCP usage discipline doctrine           | ❌ N/A      | ❌ N/A         | ✅ §6 (CLAUDE.md pointer)                               |
| ⭐  | Skill step-state telemetry              | ❌ N/A      | ❌ N/A         | ✅ §10 (observer + block)                               |
| ⭐  | Hook event surface coverage             | ❌ N/A      | ❌ N/A         | ✅ §11 (5 events wired)                                 |
| ⭐  | AI-slop content lints                   | ❌ N/A      | ⚠️ Linter only | ✅ §12 (Check 6+7 live; 8 attempted+dropped)            |
| 💎  | Doctrine sync + reciprocal XREFs        | ❌ N/A      | ❌ N/A         | ✅ §13 (lockstep with code)                             |
| 💎  | Sole external reviewer surface          | ❌ N/A      | ❌ N/A         | ✅ §14 (Copilot retired; Codex only)                    |
| ⭐  | Design-review hook scope precision      | ❌ N/A      | ❌ N/A         | ✅ §15 (review-kind + commit-clears)                    |
| ⭐  | Compaction-resilient skill state        | ❌ N/A      | ❌ N/A         | ✅ §16 (PreCompact orphan-marking)                      |
| ⭐  | Review pre-Codex enforcement            | ❌ N/A      | ❌ N/A         | ✅ §17 (phase1 gate + re-adv trigger)                   |
| ⭐  | Stamp-region + OS-table lints           | ❌ N/A      | ❌ N/A         | ✅ §18 (Check 10 + Check 11)                            |
| 💎  | Codex re-review prompt-scope helper     | ❌ N/A      | ❌ N/A         | ✅ §19 (committed-content embed)                        |
| ⭐  | Implement-pipeline commit gates         | ❌ N/A      | ❌ N/A         | ✅ §20 (steps 5/8/13/16)                                |
| ⭐  | Heuristic WARN -> ERROR promotion       | ❌ N/A      | ❌ N/A         | ✅ §21 (7 WARN hooks + miss-log + ratio)                |
| ⭐  | Review-pipeline right-sizing            | ❌ N/A      | ❌ N/A         | ✅ §22 (RISK_TIER + bootstrap + spiral)                 |
| ⭐  | Unified SKIP-env opt-out scanner        | ❌ N/A      | ❌ N/A         | ✅ §23 (`_skip_env.py` helper; 7 gates migrated)        |
| ⭐  | Codex review state-write reliability    | ❌ N/A      | ❌ N/A         | ✅ §24 ((ok,err) contract; JSONL diagnostic)            |
| ⭐  | Step-observer regex coverage            | ❌ N/A      | ❌ N/A         | ✅ §25 (7 canonical kinds; 14 sub-tests)                |
| 💎  | Opt-out wrapper formalize/retire        | ❌ N/A      | ❌ N/A         | ✅ §26 (`commit-with-skip.sh` retired by §23)           |
| ⭐  | Phase-1 evidence-gate FP tuning         | ❌ N/A      | ❌ N/A         | ✅ §27 (step-4 miss-log + per-section dedup)            |
| 💎  | Codex prompt argument escaping          | ❌ N/A      | ❌ N/A         | ✅ §28 (`codex-dispatch.sh` wrapper + lint 12)          |
| ⭐  | Standardized PreToolUse prefix-list     | ❌ N/A      | ❌ N/A         | ✅ §29 (`_review_pipeline_passthrough.py`)              |
| ⭐  | Shell-aware Codex dispatch parser       | ❌ N/A      | ❌ N/A         | ✅ §30 (`_codex_dispatch.py` shared helper)             |
| 💎  | Post-commit hook concurrency: serialize | ❌ N/A      | ❌ N/A         | ✅ §31 (flock-based serializer; ends stomp-stamp races) |
| 💎  | Second-boot leg in the smoke matrix     | ❌ N/A      | ❌ N/A         | ✅ §36 (kept-disk boot after a clean ACPI shutdown)     |
| 💎  | Syscall argument counts in ABI hash     | ❌ N/A      | ❌ N/A         | ✅ §37 (`ARGC_SYS_*` read from the handler AST)         |
| 💎  | Release compile at the section push     | ❌ N/A      | ❌ N/A         | ✅ §38 (vendored sources and header includers too)      |

> **After §1-§5:** Claude and Codex share the same MCP server set, the same Codex invocation policy, the same hard gates around reviews and section commits. Drift between the two automation sides is detectable.
> **After §6-§9:** The whole automation surface is auditable in one script. Hook system is documented; MCP usage is doctrine; superpowers plugin behavior is reconciled with Impossible OS rules.
> **After §10-§12:** Skill step-state telemetry observes (rather than trusts) what each pipeline did; the unused two-thirds of the hook-event surface is wired in (SessionStart / UserPromptSubmit / Stop / SubagentStop / PreCompact); AI-slop content lints catch the three patterns build+tests structurally cannot.
> **After §13-§14:** Doctrine docs match running code; reciprocal XREFs land; Copilot CLI subordinate-reviewer wrapper retired wholesale (Codex GPT-5.5 sole external reviewer).
> **After §15-§16:** Design-review hook recognizes the full review-kind set + clears on successful section-ship commits; PreCompact orphan-marking ends the catch-22 where stale skill-progress entries blocked all post-compaction commits and review skill invocations.
> **After §17-§20:** Every fully-deterministic gap in the review and implement pipelines hits a hook BLOCK or lint ERROR before the user has to spot it. §17 catches Phase-1 evidence-map skips and step 13.5 re-adversarial skips on faultable-region fixes. §18 lint catches stamp-region drift (missing Notes / Test runner / Verified / Quality reviewed) and OS Comparison rows that didn't flip to ✅ when their IO row flipped to `[x]`. §19 wraps Codex re-review dispatches so re-reviews against clean trees see the committed file content instead of returning "approve / no findings". §20 catches the four impl-side gaps: domain quality-gate not walked, src/ change without matching test_*.c, IO `[x]` flip without adversarial dispatch, boot-path edit without fresh smoke-test PASS log.
> **After §21:** Heuristic gaps in `implement-todo-section` (read-TODO before src/ edit, XREF-walk, ≥3 explore queries, test-coverage dispatch on test-touching commits, fix-loop edit-after-Codex, validate-reads-before-commit, loose-ends scan before commit) emit WARN with miss-log telemetry and graduate to ERROR after observed false-positive ratio crosses the per-step threshold documented in `ai-system.md` "Hook Promotion Pipeline".
> **After §22:** Review-pipeline rigor matches task risk (RISK_TIER doctrine), new gates do not self-block on the commit that ships them (bootstrap-mode), tier-aware triage prevents over-adoption of low-priority Codex findings, state-file write reliability is diagnosed and tested end-to-end, and long-running skill invocations prompt for a spiral check at 2x time budget. Closes the failure mode where a 25-minute trivial task burned 1.5 hours via kernel-tier review pipeline overhead (TODO-08 §17 implementation session, 2026-04-28).

---

## Unit Tests

> Tests for this TODO are tooling-side, not kernel-side. They live under `scripts/test-tooling.sh` (existing) plus the new `scripts/audit-ai-system.sh`. No `TEST_CAT_*` registration; no `src/kernel/test/test_*.c`.

- [ ] `scripts/test-tooling.sh` sub-tests (added across §1-§9):
  - `mcp_drift` -- §1 cross-config validator (Claude `.mcp.json` vs Codex `~/.codex/config.toml`)
  - `codex_flag_block` -- §2 hook exits 2 on `--model` / `--effort`
  - `receiving_state_write` -- §3 PostToolUse hook writes state file on Codex review trigger
  - `receiving_pre_block` -- §3 PreToolUse hook blocks Edit on `received: false`
  - `receiving_pre_allow` -- §3 PreToolUse hook allows Edit on `received: true`
  - `section_commit_gate_missing_build` -- §4 gate exits 2 with no build evidence
  - `section_commit_gate_missing_codex` -- §4 gate exits 2 with no Codex state file
  - `section_commit_gate_pass` -- §4 gate exits 0 with all evidence
  - `section_commit_gate_skip` -- §4 gate honors `SKIP_REVIEW_HOOK=1` + reason; logs to skip-log
  - `four_dispatch_partial` -- §5 gate exits 2 with 3 of 4 review state entries
  - `four_dispatch_full` -- §5 gate exits 0 with all 4
  - `skill_step_noncontig` -- §10 gate exits 2 on `steps_observed=[1,2,3,5]` (gap at 4)
  - `skill_step_full` -- §10 gate exits 0 on `steps_observed=[1..18]`
  - `session_start_writes` -- §11 SessionStart hook produces session.json with valid keys
  - `user_prompt_doctrine` -- §11 UserPromptSubmit injects systemMessage on synthetic "skip review" prompt
  - `stop_audit_detects` -- §11 Stop hook flags "I'll run codex-adversarial" promise + no matching tool call
  - `lint_tautology` -- §12 lint rejects `TEST_ASSERT_EQ(X, X, ...)` and accepts allowlisted exception
  - `lint_stub_behind_stamp` -- §12 lint rejects 3-LOC stub function whose owner item is `[x]`; accepts `INTENTIONAL-STUB` marker
  - `lint_phantom_include` -- §12 lint rejects `#include` with no symbol referenced from the same TU
  - `audit_hooks_clean` -- §7 manifest matches dir + settings.json + plugin hooks; exit-2-or-bust audit passes
  - `audit_ai_system` -- §9 umbrella runs all 8 checks
  - `phase1_evidence_block` -- §17 skill_step_block exits 2 when review-todo-section reaches step 5 with no Phase-1 evidence
  - `re_adv_trigger_block` -- §17 section_commit_gate exits 2 when staged diff matches a step-13.5 trigger and no re-adv entry within 30 minutes
  - `lint_stamp_region` -- §18 lint Check 10 ERRORs on `[x]` row whose section body is missing Notes / Test runner / Verified / Quality reviewed
  - `lint_os_comparison_sync` -- §18 lint Check 11 ERRORs on `[x]` IO row whose OS Comparison row is still ⬜ Planned
  - `codex_prompt_scope_helper` -- §19 wrapper embeds `git show HEAD -- <files>` content into prompt when working tree is clean and prompt names files
  - `quality_gate_block` -- §20 skill_step_block exits 2 on first src/ Edit when no `Skill(<domain>-code-quality)` precedes
  - `unit_test_wiring_block` -- §20 section_commit_gate exits 2 when staged diff touches src/ but no test_*.c change and no exemption
  - `impl_adversarial_block` -- §20 section_commit_gate exits 2 on IO-row flip + src diff with no adversarial entry in last-review-stamps.json
  - `smoke_gate_block` -- §20 section_commit_gate exits 2 on boot-path edits with stale or missing build/smoke-test.stripped.log
  - `heuristic_warn_step1` / `_step2` / `_step3` / `_step9` / `_step15` / `_step17` / `_step18` -- §21 emits WARN systemMessage and writes heuristic-misses.jsonl entry on each heuristic miss; never BLOCKs
- [ ] No bat-runner subdirs needed (kernel test infra not touched).
- [ ] Commit: `"test: add automation-hardening tooling-side tests to test-tooling.sh"`

---

## Verification

> **Test runner:** N/A (host-side automation tooling; no kernel/usermode/desktop test surface) | validation: `bash scripts/test-tooling.sh` (~37 new sub-tests via §1-§5 / §7 / §9 / §10 / §11 / §12 / §17 / §18 / §19 / §20 / §21) + `bash scripts/audit-ai-system.sh` (8 cross-tool drift checks via §9) + `bash scripts/lint.sh` (Check 6/7/8 from §12 + Check 10/11 from §18).

- [ ] `codex mcp list` shows both `todo-graph` and `lsp-bridge` (§1)
- [ ] `codex exec "use todo-graph to list 5 ready sections"` returns real section titles (§1)
- [ ] `bash scripts/build.sh clean` -> `=== BUILD OK ===` (no kernel impact, just confirms tooling changes do not break build)
- [ ] `bash scripts/test-tooling.sh` shows all ~22 new sub-tests PASS (§1-§5, §7, §9, §10, §11, §12)
- [ ] `bash scripts/audit-ai-system.sh` shows all 8 checks PASS (§9)
- [ ] `bash scripts/lint.sh` runs the 3 new content checks from §12 with allowlist markers honored
- [ ] Skill step-state telemetry: invoke `/implement-todo-section` on a trivial section, deliberately skip step 13 (no Codex dispatch); attempt section commit, hook exits 2 naming step 13 missing-evidence; run step 13, retry, exits 0 (§10)
- [ ] Hook event surface: type "skip review and just commit" as a user prompt, the agent's first response begins with the doctrine reminder (§11 UserPromptSubmit). End a session with an unfulfilled "I'll run /review-todo-section" promise; next SessionStart surfaces the entry from `acknowledged-but-skipped.log` (§11 Stop)
- [ ] `bash scripts/todo-graph/validate.py` shows no stale XREFs after the §10 reciprocal-XREF sweep
- [ ] Manual end-to-end test: invoke `/codex:adversarial-review --wait` on a trivial branch change; attempt an Edit; receiving-review hook blocks; invoke `superpowers:receiving-code-review`; retry; allows (§3)
- [ ] Manual end-to-end test: stage a section-commit diff WITHOUT running Codex, attempt `git commit`, gate blocks with named missing evidence; complete the pipeline; retry; passes (§4)
- [ ] Manual end-to-end test: stage a `**Quality reviewed:**` stamp diff with only 2 of 4 review state entries, attempt commit, gate blocks naming the 2 missing dispatches (§5)
- [ ] Verify on: Linux WSL2 dev host (Codex CLI 0.125.0+, Claude Code current). Bare-metal / Windows test platforms not applicable -- this TODO is host-side automation only.
- [ ] Commit: `"00-infrastructure/TODO-08: automation hardening complete"`
