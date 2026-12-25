# Hook Manifest -- `.claude/hooks/`

> Single source of truth for every hook script the Claude Code harness runs in this repo. Edit this file in lockstep with `.claude/settings.json`. `scripts/audit-hooks.sh` cross-checks the two and fails on drift.

## Conventions

- **Event:** `PreToolUse` (fires before the tool, can BLOCK with exit 2) / `PostToolUse` (after the tool, ignores exit code; outputs `systemMessage` JSON to nudge the agent) / `SessionStart` etc.
- **Matcher:** the tool-name pattern that gates the hook (`Edit|Write|MultiEdit`, `Bash`, `Skill`, `Bash|Skill`, `Edit|Write|MultiEdit|Skill|Bash`).
- **Kind:** `BLOCK` (sys.exit(2) on policy violation) / `REMINDER` (always exits 0; emits `systemMessage`) / `SIDE-EFFECT` (writes a file or runs a side-effect tool, never blocks) / `STATE` (reads/writes `.claude/state/*` to gate downstream hooks).
- **Wrap.sh:** `Y` = invoked through `sh .claude/hooks/wrap.sh <hook> <markers>` for fast-path skip on non-matching payloads. `N` = direct `python3 <hook>` (the marker prefilter would mis-classify; see `wrap.sh` header for the eligibility rules).
- **Opt-out:** environment variable that bypasses the gate when set to `1`. `--` = no opt-out (the policy is unconditional or owns its own opt-out logic internally).
- **Block-via:** for blocking hooks, how the block is signaled. Default = `sys.exit(2)` + stderr message. Two top-of-file allowlist markers: `# block-via: permissionDecision` (cleaner JSON `{"permissionDecision":"deny",...}` envelope; cleaner 2026 alternative; none today) and `# block-via: warning-only` (STATE hook that emits stderr warnings but never blocks; the audit recognizes this so STATE hooks can keep informative `stderr.write` paths without tripping the BLOCK exit-code check).

## PreToolUse Hooks

### Matcher: `Edit|Write|MultiEdit`

| Hook | File | Kind | Wrap.sh | Markers | Opt-out | Purpose |
|---|---|---|---|---|---|---|
| domain_quality_router | `.claude/hooks/domain_quality_router.py` | REMINDER | Y | `src/`, `include/kernel/`, `user/` | -- | Routes `.c/.h/.asm/.S` edits to the matching `*-code-quality` skill reminder (boot/desktop/shell/userland/kernel). Markers cover all routing prefixes: `src/` covers `src/boot/`, `src/desktop/`, `src/shell/`, `src/kernel/`, `src/apps/`; `user/` covers the standalone userland tree; `include/kernel/` covers kernel headers. |
| unicode_dash_block | `.claude/hooks/unicode_dash_block.py` | BLOCK | N | -- | -- | Rejects edits whose `new_string`/`content` contains U+2013 / U+2014. (Markers ARE the bytes -- prefilter would mis-route.) |
| numeric_todo_shorthand | `.claude/hooks/numeric_todo_shorthand.py` | BLOCK | N | -- | -- | Rejects N.M-style subnumbering (`### 17.1`, `**3.2 ...**`) in TODO files; one continuous checklist per `## N.` only. |
| scope_gap_marker | `.claude/hooks/scope_gap_marker.py` | BLOCK | N | -- | `SCOPE-GAP-ALLOWED:` per-line marker | Rejects `// TODO`, `// FIXME`, `// HACK`, `// for now`, `STATUS_NOT_IMPLEMENTED` placeholders in source; pushes scope-gap protocol. |
| test_side_effect_ban | `.claude/hooks/test_side_effect_ban.py` | BLOCK | N | -- | `TEST-SIDE-EFFECT-ALLOWED:` per-line marker | Rejects calls to `boot_progress`, `vpd_*`, `_init`, `panic`, `boot_halt` etc. in `src/kernel/test/test_*.c`. |
| bare_section_refs | `.claude/hooks/bare_section_refs.py` | BLOCK | N | -- | -- | Rejects bare `section`-sign + digit refs in `.c/.h/.asm` comments (must qualify with external spec). |
| citation_block | `.claude/hooks/citation_block.py` | BLOCK | N | -- | `SKIP_CITATION_BLOCK=1` | Mirrors `scripts/lint.sh` Check 13: rejects review/task citations in source comments (e.g. `(Codex H1 ...)`, `Codex M3 fix:`, `incident YYYY-MM-DD`, `see commit <hash>`, `per Codex review`). Vendored paths (`include/stb_truetype.h`, `src/libs/`) exempted. |
| notes_bloat_check | `.claude/hooks/notes_bloat_check.py` | BLOCK | N | -- | -- | Rejects TODO Notes blocks > 6 bullets, with sub-bullets / per-finding adoption sub-blocks, or any single bullet exceeding 250 chars. |
| optout_env_prefix_block | `.claude/hooks/optout_env_prefix_block.py` | PreToolUse (Bash) | BLOCK | N | `OPTOUT_PREFIX_OVERRIDE` | -- | Refuses a known opt-out env var (`SKIP_REVIEW_HOOK`, `SKIP_SKILL_STEP_BLOCK`, `SKIP_CI_PARITY`, ...) set on a command that is NOT first in a chain -- `git add x && SKIP_REVIEW_HOOK=1 git commit ...`. Bash does set it for that command, but the READER is not bash: every gate resolves opt-outs through `_skip_env.py:_scan_inline`, which walks the LEADING prefix and stops at the first real token, so the assignment is never seen and the gate blocks while telling the caller to set what they just set. Fixing the caller rather than widening the scanner is deliberate -- stop-at-first-token is what stops an opt-out being armed from inside arbitrary data (a commit message, a heredoc body). Fires only on a known key, only after a chain operator, only when that key does not ALSO lead the whole command. In CLAUDE.md and in operator memory as a named quirk, and it still recurred 2026-08-10; that recurrence is why it is a gate. |
| commit_msg_backtick_block | `.claude/hooks/commit_msg_backtick_block.py` | PreToolUse (Bash) | BLOCK | N | -- | -- | Refuses a `git commit -m "<body>"` whose DOUBLE-QUOTED body carries an unescaped backtick or `$(`, which bash substitutes before git sees the message. Deliberately a PreToolUse gate and NOT a `commit-msg` hook: the shell expands at parse time, so a commit-msg hook receives the already-damaged text and finds nothing. Measured harm -- this shape once wrote a file named `s*XREF:` into the repo root, and the same hazard was found live in a test file where it passed only because two errors cancelled (v13, three items). Single-quoted bodies, `-F -` heredocs and escaped ticks are not matched; fail-open on parse difficulty. |
| todo_item_line_length | `.claude/hooks/todo_item_line_length.py` | BLOCK | N | -- | -- | Rejects new `- [ ]` / `- [x]` / `- [/]` checklist items in `todo/**/*.md` longer than 250 chars (whitelists `Commit:` items). Items are scannable summaries; file:line citations / commit hashes / fix-loop adoption traces belong in commit messages. |
| _heuristic_misses | `.claude/hooks/_heuristic_misses.py` | HELPER | N | -- | -- | Shared helper imported by `section_commit_gate` for the TODO-08 partial-enforcement heuristics. `emit_warn(repo, step, signal, detail, todo_path, section)` writes one stderr WARN AND appends one structured JSON line to `.claude/state/heuristic-misses.jsonl` (5 MiB rotate to `.1`). Every WARN site uses this so the miss-log dataset stays consistent. |
| runner_bash_guard | `.claude/hooks/runner_bash_guard.py` | BLOCK | Y | exit 2 | -- (no escape by design; hazards are main-session-only surfaces) | **2026-07-31: this gate had never fired -- 0 blocks across every run log against 11 for R4.** It keyed on `transcript_path`, which a subagent payload fills with the PARENT session's transcript, so `_is_subagent_transcript` always returned False and the backstop was INERT (it blocks on True). Found while fixing the same detector's opposite-direction failure in websearch_offload_gate (deleted 2026-11-09). Identity is now any positive agent marker. NOTE the asymmetry: a missed subagent leaves this gate inert (a gap), but leaves R4 blocking a researcher (a capability loss) -- which is why only R4 carries a valve. | Runtime backstop for the runner agent class (Check 14 roster). When a Bash call originates from a SUBAGENT (identified by `is_subagent_payload`: an `agent-*.jsonl`/`/subagents/` transcript OR any positive payload marker -- `agent_transcript_path`, `agent_id`, `agent_type`, `subagent_type`), BLOCKs Codex surfaces (CLI/wrappers/companion), mutating git verbs, mutating gh forms (incl. `gh api -X/-f/-F`), and `SKIP_*=` gate escapes with `[runner-bash-guard BLOCK]`. Main-session Bash is untouched; fail-open on malformed payloads. |
| cd_prefix_reminder | `.claude/hooks/cd_prefix_reminder.py` | REMINDER | N | -- | budgeted: 2 injections/session (`_advisory_budget`) | token-saver T3-1 -- `cd <project-dir> && ...` is redundant because the working directory PERSISTS between Bash calls (verified live). Measured 2026-07-28: **3,187 of 4,729 Bash calls (67%)** carry the prefix; only 4 are a legitimate `cd <other dir>`. The real cost is not characters -- it defeats permission-allowlist matching (`Bash(bash scripts/test.sh:*)` cannot match a `cd ... && ` string), so every prefixed variant is a fresh permission decision. WARNING-ONLY by design: the prefixed command is CORRECT, and blocking a correct command to save characters trades real friction for a cosmetic gain. Rewriting is not available -- no hook here modifies `tool_input` and the only documented envelope is `permissionDecision: deny`. Silent on `cd <other dir>`, on subdirectories, and on unprefixed commands. `--selftest`. |
| codex_dispatch_bg_reminder | `.claude/hooks/codex_dispatch_bg_reminder.py` | REMINDER | N | -- | budgeted: 2 injections/session (`_advisory_budget`) | token-saver v02 -- a Codex dispatch backgrounded as `... & wait` pays its own prompt TWICE. Bash's job-completion notice prints the whole command line back, and a dispatch's command line IS the 2-5 KB review prompt. Measured 2026-07-28 across 11 broker calls on one segment: **`& wait` averaged 4,935 result chars against 851 for `2>&1 \| tail -N`** (n=4 vs 7), same script and same work, and every one of those tokens is re-read on each remaining turn because cache-read is quadratic in segment length. The `&` buys nothing: the broker already detaches the review into its own `systemd-run` scope and returns immediately. Bundling the kinds is NOT the alternative -- the broker header forbids it because per-kind gate receipts parse the command line -- so the fix is one PIPED dispatch per kind. WARNING-ONLY: the backgrounded command is CORRECT (it dispatches, it registers, the review runs), and blocking it would trade a real review for a token saving. Silent on the piped shape, on `&&`, on `2>&1`, and on unrelated backgrounding. `--selftest`. |
| attended_repair_guard | `.claude/hooks/attended_repair_guard.py` | BLOCK | N | -- | `ATTENDED_REPAIR_OVERRIDE=1` | **Interactive session only, and only while a run is LIVE** (`OVERNIGHT_SEQUENCER_RUN=1` returns 0 immediately, so it is structurally incapable of wedging the run it protects; with no active `sequencer-run.json` it is silent, so ordinary solo work is untouched). Blocks whole-tree git verbs in the attended half of the self-improvement loop: `git add -A`/`--all`/`.`/bare `-u`, `git commit -a`, `git stash`, `git reset --hard`, `git checkout .`/`restore .`, `git clean -f`. WHY: the run executes the LIVE WORKING TREE, which is what makes attended control-plane repair possible at all (the run may only FILE those findings into the newest `todo/overnight-runner-improvements/` and `todo/token-saver/`). The sharing cuts both ways -- the recorded 2026-07-28 incident had the RUN's `git add -A` sweep the operator's `token-saver-v03.md` into its index; the operator-side converse sweeps a half-finished section into an unrelated commit, and stash/reset/checkout/clean DESTROY a section's uncommitted work with no reviewer and no receipt. Explicit paths (`git add a b`, `git add -u todo/`) always pass. **Also requires a PATH-LIMITED commit (`git commit ... -- <paths>`) while a run is live**: staging explicit paths is NOT sufficient, because the INDEX is shared -- measured 2026-07-31, an attended commit that had added only its own four files still swept the run's already-staged section deferral, since `git commit` takes the whole index. The block message names the live run's phase/file/section, so the operator can see what they were about to sweep. **Run state is resolved from the PRIMARY worktree** (`git rev-parse --git-common-dir`), not the caller's root: `.claude/state/*` is gitignored and therefore per-worktree, so a guard keyed on "my root" goes inert the moment an operator works from a repair worktree -- exactly when it is needed. shlex-tokenized + control-operator segmented via `_codex_dispatch` (so `git -C /p add -A`, env prefixes and `&& git stash` are all seen), never raw regex. Fail-open. `--selftest` (28 cases). |
| todo_wrap_reminder | `.claude/hooks/todo_wrap_reminder.py` | REMINDER | N | -- | budgeted: 2 injections/session (`_advisory_budget`) | Hard-wrapped prose in `todo/**.md`. The convention is ONE PARAGRAPH PER LINE, wrapped by the reader's editor; a fill column makes a section inconsistent with the file around it and turns every later edit into a reflow. Measured 2026-07-28 on TODO-21 after two sections were authored at 120 cols: **sections 19-20 averaged 102 chars/line (max 121) against 209 (max 3655) for the rest of the file.** **The obvious rule was measured and REJECTED:** "a paragraph must be one line" flags 236 of 255 todo files, because multi-line prose blocks are normal. The real signature of a fill column is several lines whose widths cluster in a narrow band (spread <= 22, within 78-138) AND whose breaks land mid-sentence -- that detector flags 36 files, matching the known offenders. WARNING-ONLY twice over: the content is correct and only its shape is off, and a blocking gate here would fire on the unattended runner's own TODO edits, where a wedge costs a night. Repair side is `scripts/todo-reflow.py`, wired into `validate-todo-file`. **Also warns on the OPPOSITE failure (added 2026-07-30): a continuation line over `CONT_CAP` = 1,000 chars.** The 250-char cap binds only the LEAD, so item BODIES grew unbounded -- every review round appended to the same paragraph until TODO-04's QEMU-reap item carried eight separate `[high]` findings in one 4,865-char line (27 lines over 1,200 in that file alone). Measured over all 2,446 `todo/` continuation lines: p50 74, p90 441, p97 861, so the cap sits between p97 and p99 and flags 2.2%. Repair is indented sub-bullets, NOT a fill column; sub-bullets are excluded from the check because they are the fix, and they are the only multi-line body shape stable under `todo-reflow.py`. Separate `_advisory_budget` key (`todo_wrap_reminder_body`) so the two opposite habits cannot silence each other. `--selftest`. |
| search_offload_gate | `.claude/hooks/search_offload_gate.py` | RETIRED | -- | -- | **RETIRED 2026-07-28 -- unwired from settings.json, never fires** | **Retired by live evidence from the 2026-07-28 canary run: the saving was never real.** This row previously claimed the Grep/Glob TOOL's "output does not land in the main context" -- false. EVERY tool result lands in context, the Grep tool's included, and the blocked `grep -n X file \| head -20` vs the piped form it was pushed into, `cat file \| grep -n X \| head -20`, return IDENTICAL output. Measured cost: 3 tool calls where 1 would do, zero context saved, and the run settled on `cat file \| grep` as its standing idiom. Not repairable by rewording (bounded output and agent offload are owned by other gates). File retained as the record. **A second fault was briefly claimed on 2026-07-28 and is WRONG:** that the headless run has no Grep tool, from ONE `Grep is not available in this session` error at 02:03:44 -- the same run then made 14 successful Grep calls from 02:26 on. Grep is a DEFERRED tool whose schema loads via ToolSearch; that error was an unloaded schema, not an absent tool. Original design notes below. ~~token-saver T2-3 -- reroutes a LEADING file search (`grep`/`rg`/`find` family) to the Grep/Glob TOOL, whose output does not land in the main context. Measured 2026-07-27: `bash_search` was 885 calls, the second-largest main-session consumer. **Only ~663 of those are addressable and the difference is the design:** a search after a `|` filters another command's STDOUT, which the Grep tool cannot do, and ~1,619 commands (a third of Bash traffic) do not shlex-parse at all -- both are allowed. Judges ONLY the first real segment, so `sed -i ... && grep -c ...` is NOT blocked (rejecting it would reject the WRITE, not just the search -- found by validating against real command history). Tokenized, never regex: a `\|` alternation inside a quoted grep pattern reads as a pipe to a regex. `--selftest`. Code: `[SEARCH-OFFLOAD]`. **ANTI-WEDGE VALVE added 2026-07-28 (canary-readiness check, before any unattended arm):** the same command is released after 2 blocks. The Grep tool covers -n/-A/-B/-C/-c/-l/head_limit but CANNOT do shell aggregation (`grep -o ... | sort | uniq -c`, `grep ... | awk ...`), and a headless run cannot unset `OVERNIGHT_SEQUENCER_RUN`, so without a valve a genuinely needed pipeline was blocked forever. Keyed on the exact command, so insisting on one pipeline does not disable the gate for anything else.~~ |
| _advisory_budget | `.claude/hooks/_advisory_budget.py` | HELPER | N | -- | -- | token-saver T1-4 -- per-SESSION budget for ADVISORY injections. `should_emit(root, hook, cap=2, session_id)` returns False once a hook has injected `cap` times this session, and COUNTS the suppressions in `.claude/state/advisory-budget.json` so the volume stays measurable for the later retire-or-promote call. Every systemMessage is re-read in the cached prefix on every later turn, so the 40th identical reminder is pure cache-read. REMINDER-class hooks only: a BLOCK's fire means it BLOCKED, so budgeting one would punch a hole in a gate. Fail-open in the EMIT direction -- a budget bug must never silence a hook. `--selftest`. |
| _skip_env | `.claude/hooks/_skip_env.py` | HELPER | N | -- | -- | TODO-08 §23 -- shared SKIP-env scanner used by the PreToolUse gates that honor a `SKIP_*` (or similar) opt-out env. `read_skip_envs(cmd, keys, fallback_to_environ=True)` merges inline-cmd-env-prefix (`SKIP_FOO=1 git commit ...`, `env SKIP_FOO=1 ...`, `sudo SKIP_FOO=1 ...`) with `os.environ`; inline wins on key collision. Each consumer passes an EXPLICIT key list (not a prefix) to prevent suffix-collision capture of unrelated secrets. Consumers: `section_commit_gate` (delegated `_scan_inline_env_prefix`) and the other `SKIP_*`-honouring hooks. |

### Matcher: `Task|Agent`

| Hook | File | Kind | Wrap.sh | Markers | Opt-out | Purpose |
|---|---|---|---|---|---|---|
| agent_result_cache (pre) | `.claude/hooks/agent_result_cache.py` | BLOCK | N | -- | `AGENT_RESULT_CACHE_DISABLE=1` | On a cacheable analyst dispatch whose key (agent type + prompt scope (P2.3: the CANONICAL file/section scope for mapper agents -- todo path + section + source paths with line numbers stripped -- so an unchanged tree hits across differently-worded rounds; the verbatim normalized prompt only for researchers) + git content fingerprint of the scopes that agent reads) matches a stored report, BLOCKS the re-dispatch (exit 2) and returns the cached report in the block message -- an identical dispatch over byte-identical inputs re-derives the same answer, so the model reuses it instead of paying Sonnet again. Force a fresh run by editing the tree (any relevant content change alters the key) or, for a researcher, changing the prompt; for a MAPPER agent, prose tweaks no longer bust the key -- change the file/section scope or the content. Cacheable set: kernel-explorer, section-context-mapper, concurrency-evidence-mapper, review-evidence-mapper, test-coverage-mapper, xref-dependency-mapper. **T2-2 ROOT CAUSE FIXED 2026-07-27 (155 stores / 0 hits, all time).** The key used to include a fingerprint of the WHOLE source tree (`SRC_PATHS`), so ANY edit anywhere invalidated every entry -- and the designed hit case is a mapper re-dispatched across review rounds, i.e. exactly when a fix loop is editing code. Editing `src/desktop/foo.c` invalidated a cached `kernel-explorer` report about `src/kernel/quota/`. The filename key is now the SCOPE (agent + canonical scope prose); FRESHNESS is a separate check against `covered_fp`, a fingerprint over the paths the report ACTUALLY covered (taken from the prompt AND the report, since an explorer follows callers beyond the files it was handed). Fails toward a MISS on a missing fingerprint, an unreadable tree, or any mismatch -- a false hit is a quality loss. Pre-existing entries carry no `covered_fp` and are never served. |


### Matcher: `Edit`

| Hook | File | Kind | Wrap.sh | Markers | Opt-out | Purpose |
|---|---|---|---|---|---|---|
| edit_preflight | `.claude/hooks/edit_preflight.py` | BLOCK | N | -- | -- | Deterministic Edit preflight (102/544 Edit attempts failed in run-20260710, mostly stale old_string): 0 matches -> `[EDIT-STALE]` block including the CLOSEST real lines from the current file so the retry re-anchors on current content; 2+ matches without replace_all -> `[EDIT-AMBIGUOUS]` block with the count. Fail-open; `--selftest`. Codes: docs/infrastructure/hook-codes.md. |
### Matcher: `Bash`

| Hook | File | Kind | Wrap.sh | Markers | Opt-out | Purpose |
|---|---|---|---|---|---|---|
| accepted_xref_block | `.claude/hooks/accepted_xref_block.py` | BLOCK | N | -- | -- | At `git commit`, BLOCKs staged TODO diffs containing bare `> **Accepted:**` / `> **Deferred:**` XREFs lacking a parenthetical anchor. |
| codex_model_flag_block | `.claude/hooks/codex_model_flag_block.py` | BLOCK | N | -- | `CODEX_FLAG_OVERRIDE=1` | BLOCKs Bash invocations that pass `--model` / `--effort` / `-m` / `-e` / `-c model=...` to Codex. |
| section_commit_gate | `.claude/hooks/section_commit_gate.py` | BLOCK+WARN | N | -- | `SKIP_REVIEW_HOOK=1` (+ `SKIP_REVIEW_HOOK_REASON`); `SKIP_SMOKE_GATE=1` (+ `SKIP_SMOKE_GATE_REASON`) for §20 step-16 only | BLOCKs `git commit` of a section-ship signature without build + Codex + receiving-review evidence. TODO-08 §17 extension: also BLOCKs commits whose staged C/H diff matches step-13.5 triggers when no recent `re-adversarial` stamp exists. TODO-08 §20 extensions (impl-pipeline gates): step-8 test-wiring (require staged or HEAD `test_*.c` matching surface, or `**Note:** No <surface> test surface` exemption), step-13 impl-side adversarial dispatch (`[review-kind: adversarial-impl]` distinct from review-side), step-16 boot-path smoke test (validate `Boot complete` + `C:\>` markers in `build/smoke-test.stripped.log` with mtime > staged file mtime). TODO-08 partial-enforcement heuristics (4 WARN-only): step-9 test-coverage Codex dispatch missing on test-touching commits; step-15 no Edit between latest Codex and commit; step-17 thin validate phase (<2 Read/Grep since latest Codex); step-18 no TODO/FIXME/HACK/STATUS_NOT_IMPLEMENTED Grep since last src/ edit. WARN paths emit stderr + miss-log entry, never block. |

### Matcher: `WebSearch|WebFetch`

| Hook | File | Kind | Wrap.sh | Markers | Opt-out | Purpose |
|---|---|---|---|---|---|---|

### Matcher: `Read`

| Hook | File | Kind | Wrap.sh | Markers | Opt-out | Purpose |
|---|---|---|---|---|---|---|

### Matcher: `Skill`

| Hook | File | Kind | Wrap.sh | Markers | Opt-out | Purpose |
|---|---|---|---|---|---|---|
| skill_pipeline_reminder | `.claude/hooks/skill_pipeline_reminder.py` | REMINDER | Y | `implement-todo-section`, `implement-ssdt-range`, `review-todo-section`, `quality-review-section`, `create-todo`, `complete-todo-file` | -- | On flagship-skill invocation, emits the "no corner cutting / completion-first" reminder. |
| overnight_plugin_skill_block | `.claude/hooks/overnight_plugin_skill_block.py` | BLOCK | N | -- | `OVERNIGHT_PLUGIN_SKILL_OVERRIDE=1` | Rejects the unguarded plugin overnight skills (`overnight-runner:schedule`, `overnight-runner:start`) in this repo; overnight runs MUST arm via `.claude/skills/overnight-sequencer/arm-sequencer.sh` (run_phase_guard-protected, ChromeMCP-off, watchdog `*:0/10`). The plugin path arms no repo guard and thrashes on relaunch. |

## PostToolUse Hooks

### Matcher: `Bash`

| Hook | File | Kind | Wrap.sh | Markers | Opt-out | Purpose |
|---|---|---|---|---|---|---|
| post_commit_smoketest | `.claude/hooks/post_commit_smoketest.py` | REMINDER | N | -- (alias-aware) | -- | After a `git commit` (alias-aware) touching `.c/.h/.asm/.ld`, runs `scripts/test.sh QUIET=1` and reports via systemMessage. `if: Bash(git commit:*)`. |
| post_commit_smoketest_boot | `.claude/hooks/post_commit_smoketest_boot.py` | REMINDER | N | -- (alias-aware) | -- | After a `git commit` (alias-aware) touching a path `scripts/overnight/verify_tier.py` classifies as product or boot (sources, headers, user code, the build and its scripts, shipped resources, an unclassified path), says via systemMessage whether a passed smoke test covers the commit, and names the command when none does; it starts no build or boot itself (2026-12-25: its 60 s cut a clean build short and left `build/` empty). Broadened from a boot-path allowlist 2026-07-27: the list had live counterexamples (quota DPC runs during boot; exec handoff lives in task.c) and a smoke run is ~2.7s on KVM; the paths moved to verify_tier.py, the one list, 2026-12-04. `if: Bash(git commit:*)`. |
| codex_review_reception_reminder | `.claude/hooks/codex_review_reception_reminder.py` | REMINDER | Y | `adversarial-review` | -- | After a `codex-companion.mjs adversarial-review` Bash, emits the `receiving-code-review` discipline reminder. |

### Matcher: `Task`

| Hook | File | Kind | Wrap.sh | Markers | Opt-out | Purpose |
|---|---|---|---|---|---|---|
| agent_dispatch_recorder | `.claude/hooks/agent_dispatch_recorder.py` | STATE | N | -- | -- | After every `Agent`/Task dispatch, atomically records the dispatch (subagent type + HEAD sha + ts) into `.claude/state/last-agent-dispatch.json`, which `xref_dispatch_reminder` and `read_offload_reminder` read to tell whether an agent ran recently. Records every type of a batch (`subagent_types`, from the agy bridge). Never blocks; a dispatch it cannot record (no checkout, failed write) exits 1 with the reason. |
| agent_result_cache (post) | `.claude/hooks/agent_result_cache.py` | STATE | N | -- | `AGENT_RESULT_CACHE_DISABLE=1` | Stores each cacheable analyst dispatch's report into `.claude/state/agent-cache/` keyed by sha256(agent type + prompt scope (P2.3: the CANONICAL file/section scope for mapper agents -- todo path + section + source paths with line numbers stripped -- so an unchanged tree hits across differently-worded rounds; the verbatim normalized prompt only for researchers) + git content fingerprint of the scopes that agent reads). Content-addressed: any relevant edit changes the key, so staleness is impossible by construction. Bounded (64 entries, 32 KB reports, 7-day hygiene prune). Fail-open. |

### Matcher: `Bash|Skill`

| Hook | File | Kind | Wrap.sh | Markers | Opt-out | Purpose |
|---|---|---|---|---|---|---|
| codex_review_completed | `.claude/hooks/codex_review_completed.py` | STATE | N | -- | -- | Records the just-completed Codex REVIEW dispatch into `.claude/state/last-codex-review.json` (review state `section_commit_gate` reads, and the four-dispatch counter). Performs file-locking and hash gating. Receipt-state firewall (Option A, 2026-07-11): a WRITE-capable dispatch (`task --write` / `--sandbox workspace-write\|danger-full-access` / `--full-auto` / `--yolo`) is Codex making changes, not reviewing, so `_classify` returns no-op and it NEVER records -- an interactive rescue can't satisfy/queue a review gate. `--selftest`.  **2026-07-31 section-attribution fix:** `_SECTION_RE` required whitespace after `section`, so the runner's own `section-39` prompt shape parsed to nothing and `<kind>_section` silently kept the PREVIOUS section's number -- 3 refused commits + 3 redundant dispatches before diagnosis. Separators are now `[\s\-_:]`; an unparseable section now CLEARS `<kind>_section` (fail-closed) instead of leaving a stamp that claims a review for a section it was never dispatched against. Compound-dispatch recognition was tested and found already correct (6 shapes), so no recogniser was loosened. |
| skill_step_observer | `.claude/hooks/skill_step_observer.py` | STATE | N | -- | -- | After every Edit/Write/MultiEdit/Bash/Skill, walks transcript_path to find the active multi-step skill, looks up the step-evidence map, and records observed steps in `.claude/state/skill-progress.json`. Per-skill latest-invocation-wins; state keyed on `started_head_sha`. TODO-08 §16: skips entries with `compaction_orphaned: true` when picking the active skill, AND archives an existing-orphaned-entry-under-the-same-skill-name to `<skill>.orphan.<orphan_ts_ns>` before creating a fresh entry (prevents post-compaction step evidence from being recorded into an orphaned entry the blocker ignores). Imports `skill_step_map` for the evidence rules. |

### Matcher: `Edit|Write|MultiEdit`

| Hook | File | Kind | Wrap.sh | Markers | Opt-out | Purpose |
|---|---|---|---|---|---|---|
| todo_edit_reminder | `.claude/hooks/todo_edit_reminder.py` | REMINDER | Y | `todo/` | -- | After a TODO `.md` edit, suggests `validate-todo-file` if the change was structural. |
| todo_format_check | `.claude/hooks/todo_format_check.py` | REMINDER | N | -- | -- | After a TODO `.md` Write/Edit, warns on a fenced C block over 15 lines (opt-out `spec-block-ok`) and on a `(N.M Title)` checklist label; fence state from the shared tracker; fixtures in `scripts/tests/test_todo_format_check.py`. |
| test_wiring_reminder | `.claude/hooks/test_wiring_reminder.py` | REMINDER | Y | `src/kernel/test/` | -- | After a `test_*.c` edit, reminds the test-wiring checklist (registration, category, runner-init). |
| test_message_uniqueness | `.claude/hooks/test_message_uniqueness.py` | REMINDER | N | -- | -- | After a `test_*.c` edit, flags duplicate `TEST_ASSERT*` message strings. |
| test_pending_reminder | `.claude/hooks/test_pending_reminder.py` | REMINDER | N | -- | -- | After a `test_*.c` edit, flags `STATUS_NOT_IMPLEMENTED`-as-expected without `TEST_PENDING`. |
| skill_claudemd_sync_reminder | `.claude/hooks/skill_claudemd_sync_reminder.py` | REMINDER | Y | `.claude/skills/` | -- | After a skill `.md` edit, nudges to keep CLAUDE.md Skills table in sync if structural. |
| scope_gap_dedup_check | `.claude/hooks/scope_gap_dedup_check.py` | REMINDER | N | -- | -- | After a TODO edit, flags scope-gap dedup misses against existing TODOs. |
| accepted_xref_warn | `.claude/hooks/accepted_xref_warn.py` | REMINDER | N | -- | -- | After a TODO edit, warns on Accepted/Deferred XREFs lacking concrete parentheticals (commit-time blocker is `accepted_xref_block`). |
| todo_graph_auto_rewrite | `.claude/hooks/todo_graph_auto_rewrite.py` | SIDE-EFFECT | N | -- | -- | After a TODO `.md` edit, runs `todo-graph/validate.py --fix-line-numbers --write` in the tree that holds the edited file, and only when that tree is a registered worktree of this repository (a linked worktree's edit never rewrites the session's tree, and no other checkout's code runs), to keep stamp parentheticals fresh. Surfaces every non-zero result via systemMessage: rc 1 incomplete (ambiguous, unresolvable or missing-item stamps), rc 2 refused, anything else or a timeout as unfinished; fixtures in `scripts/tests/test_todo_graph_auto_rewrite.py`. |

## Helper Modules (imported by hooks, not invoked directly)

| Module | File | Importers | Purpose |
|---|---|---|---|
| _bash_lexer | `.claude/hooks/_bash_lexer.py` | `section_commit_gate.py`, `_codex_dispatch.py` | Shared bash shell lexer (`_BashLexer`), token types (`_Op`, `_ProcSub`), reread budget, and `_flock_prefix` / `_walk_wrappers` prefix readers. Extracted from `section_commit_gate.py` so cold Bash safety guard processes (`attended_repair_guard.py`, `runner_bash_guard.py`) parse each command once without loading the full commit gate (TODO-08 §90). |
| skill_step_map | `.claude/hooks/skill_step_map.py` | `skill_step_observer.py`, `section_commit_gate.py` | Step-evidence rules for the 5 multi-step skills + required-terminal-step lists. Pure data module; no `stderr.write` and no exit paths. |
| _tree_modules | `.claude/hooks/_tree_modules.py` | `section_commit_gate.py`, `post_commit_smoketest_boot.py` | `load(root, name)` imports `scripts/overnight/<name>.py` (the tier classifier, the receipts) from the tree being judged, falling back to the hook's own tree only when that tree has no copy; a copy that fails to load gives None, never another tree's rules. (TODO-11 section 19.) |
| _postcommit_lock | `.claude/hooks/_postcommit_lock.py` | `post_commit_smoketest.py`, `post_commit_smoketest_boot.py` | Shared non-blocking flock helper at `/tmp/impossible-os-postcommit.lock` (overridable via `IMPOSSIBLE_OS_POSTCOMMIT_LOCK`). `try_acquire()` context manager + `emit_deferred()` JSON systemMessage helper + `run_with_group_timeout()` Popen wrapper that uses `start_new_session=True` + `os.killpg(SIGKILL)` on TimeoutExpired so QEMU/make descendants are reaped before the lock releases. (TODO-08 §31.) |
| runner_status | `.claude/hooks/runner_status.py` | `session_brief_inject.py`, `run_phase_guard.py` | Awareness-layer brief generator. Aggregates scattered run-state (guard cursor/phase, gate state-files, git, the doctrine Run Log) plus the curated `.claude/state/live-gotchas.md` registry into a compact brief. `full_brief(root)` is the SessionStart pull; `anchor_line(root)` is the one-line push the guard emits at phase transitions. Also a CLI (`runner_status.py [--root PATH] [--anchor]`). Read-only; fail-open; stdlib only. |
| test_postcommit_lock | `.claude/hooks/test_postcommit_lock.py` | (test harness, not a hook) | Standalone unit test for `_postcommit_lock.py` -- 6 sub-tests: first acquirer wins, second sees held, auto-release on context exit, deferred-message JSON shape, env override path, `run_with_group_timeout` reaps grandchild process group. Run: `python3 .claude/hooks/test_postcommit_lock.py`. Listed here for `audit-hooks.sh` Check 1 (every file in `.claude/hooks/` needs a manifest row); not invoked by the harness. |

## SessionStart / UserPromptSubmit / Stop / SubagentStop / PreCompact Hooks

| Hook | File | Event | Kind | Wrap.sh | Markers | Opt-out | Purpose |
|---|---|---|---|---|---|---|---|
| session_start | `.claude/hooks/session_start.py` | SessionStart | STATE | N | -- | -- | Writes `.claude/state/session.json` (sid + ts + cwd + head_sha); truncates `tool-history.jsonl` if > 7 days old; surfaces last `acknowledged-but-skipped.log` entry as systemMessage. |
| session_brief_inject | `.claude/hooks/session_brief_inject.py` | SessionStart | REMINDER | N | -- | -- | Awareness layer: injects `runner_status.full_brief(root)` (guard cursor/phase, gate state, git state, obligations, live-gotchas, recent decisions) as `additionalContext` so a fresh or post-compaction session re-orients without re-deriving run state. Read-only; fail-open. |
| user_prompt_doctrine | `.claude/hooks/user_prompt_doctrine.py` | UserPromptSubmit | REMINDER | N | -- | -- | Scans user prompt for bypass-shape phrases (`skip review`, `just commit`, `bypass the gate`, etc.) and injects systemMessage with the relevant doctrine + opt-out env vars. Never blocks. |
| heliograph_inbox | `.claude/hooks/heliograph_inbox.py` | SessionStart, UserPromptSubmit | REMINDER | N | -- | absent `helio` on PATH (does nothing) | Passes `helio hook claude` output through: new Heliograph messages from other agent sessions, framed by helio as information, never an instruction. `helio.conf` names this repository `impossible-os`, lane `main`. Fail-open; a 3-second limit stops helio's process group. Self-test: `--selftest`. |
| interactive_offload_router | `.claude/hooks/interactive_offload_router.py` | UserPromptSubmit | REMINDER | N | -- | rate-limited: 2 injections/session (`_advisory_budget`) | Matches offloadable task shapes in the user prompt (validate TODO, run tests, explore kernel, git archaeology, CI state, log analysis) and injects a systemMessage naming the default specialist agent (CLAUDE.md interactive-offload doctrine). Never blocks. **T1-4 (2026-07-27): rate-limited to 2 injections per session.** Measured 487 injections across the offload-events log with ZERO recorded follows -- the largest advisory emitter and the least heeded. Suppressions are counted in `.claude/state/advisory-budget.json`, not discarded. |
| inline_churn_monitor | `.claude/hooks/inline_churn_monitor.py` | PostToolUse (Bash/Read/Grep/Glob/Agent/Task) | REMINDER | N | -- | -- | Counts inline legwork ops since the last Agent dispatch (state: `.claude/state/inline-churn.json`); at 25 ops (re-warn every 25) injects a systemMessage naming the offload routes. Reset on any Agent/Task dispatch. Catches mid-task fan-out drift the prompt-time router cannot. Never blocks. |
| verify_cadence_reminder | `.claude/hooks/verify_cadence_reminder.py` | PostToolUse (Bash) | REMINDER | N | -- | -- | P3.3: overnight SECTIONS phase only. Counts FULL-suite (`scripts/test.sh` with no `SUITE=`) and SMOKE (`test-smoke`) runs per cursor section (state: `.claude/state/verify-cadence.json`, reset when the section cursor moves); at >=2 smoke or >=3 full-suite mid-loop injects a systemMessage nudging TARGETED `SUITE=xx` during the fix loop and ONE full+smoke at the section boundary (measured ~40 builds / ~17 smoke in one section). Targeted `SUITE=` runs are never counted. Never blocks -- smoke stays unconditional at the boundary. |
| inflight_race_guard | `.claude/hooks/inflight_race_guard.py` | PreToolUse (Task/Agent -> record), PostToolUse (Grep/Read -> check), SubagentStop (clear) | REMINDER | N | -- | `.claude/state/inflight-dispatch.json` | D1: records the source-file set an in-flight EXPLORATORY agent (kernel-explorer / *-mapper / Explore) was dispatched to map; on the FIRST Grep/Read whose path/pattern overlaps a mapped file by basename, injects a one-line "you are racing the in-flight <agent>" reminder (block on it, or do NON-overlapping work). Warns ONCE per dispatch; non-exploratory dispatches arm nothing; non-overlapping work stays silent (the correct parallel pattern); 15-min TTL backstop if SubagentStop is missed. Recording on PRE (not POST) so a synchronous agent's SubagentStop closes the window before any grep false-matches. Never blocks; fail-open. |
| gate | `.claude/hooks/gate.py` | HELPER (not settings-wired) | N | -- | -- | -- | Holds `FROZEN`, the files the unattended run may never edit: `run_phase_guard` refuses an edit to one, and `scripts/overnight/supervisor.py` never undoes one. Its log/enforce wrapper and `.claude/gate-modes.json` were deleted 2026-11-09 with the 22 process gates they ran. |
| artifact_pipe_guard | `.claude/hooks/artifact_pipe_guard.py` | PreToolUse (Bash) | REMINDER | N | -- | -- | Warns when `run-artifact.sh` is piped into a truncation/filter stage (tail/head/grep/sed/awk/...) that masks the child exit code, so a broken build/test otherwise passes silently as a green tool result (I1, run-20260713-120304.log:185). Silent on the standalone shape, on a guarded pipeline (`pipefail` / `PIPESTATUS`), and on `\| python3` / `\| jq` envelope parsing. Warning-only + fail-open BY DESIGN; the authoritative fix is the un-maskable `.claude/state/last-artifact.json` sink the wrapper now writes (real `exit` field) + the failure-ledger seeding on nonzero. |
| read_offload_reminder | `.claude/hooks/read_offload_reminder.py` | PostToolUse (Read) | REMINDER | N | -- | `.claude/state/read-offload.json` | Overnight runs only: 4+ distinct big files (> 32 KB) fully read in the main context within 10 min with no Agent dispatch in the last 15 min injects a systemMessage naming the analyst routes (kernel-explorer / Explore / todo-validation-mapper / review-evidence-mapper). Companion to slice_read_reminder (single-file re-reads); covers bulk exploration ACROSS files (2026-07-04 post-mortem: 8.27M input tokens in one 16-min session of sequential full-file reads). Never blocks. `--selftest`. |
| edit_retry_reminder | `.claude/hooks/edit_retry_reminder.py` | PostToolUseFailure (Edit\|MultiEdit) | REMINDER | N | -- | -- | Fires only on the "String to replace not found in file" Edit/MultiEdit failure (NOT the freshness-gate failure, which is already self-explanatory): extracts a short fragment of the attempted `old_string` and suggests a targeted Grep to find the actual current text before retrying, instead of a blind whole-file re-read + second guess. Measured (2026-07-04 overnight run): 28 such failures in one 14h run. Never blocks. `--selftest`. |
| review_round_guard | `.claude/hooks/review_round_guard.py` | CLI helper (not settings-wired) | GATE (exit 2 = CAPPED) | N | `OVERNIGHT_REVIEW_NOPROGRESS_CAP` / `OVERNIGHT_REVIEW_ROUND_CEILING` | `.claude/state/review-rounds` | Pass counter for Codex review loops: `--bump <todo>#<section> --highest <level> --progress new\|none`; caps at the pin's `pass_cap`, and at `no_progress_cap` stalled passes only when the pin names one (it names none since 2026-11-20) -- durable, compaction-surviving state complementing implement-todo-section step 13.5's narrative rule. `--selftest`, `--pin PATH`. |
| review_convergence | `.claude/hooks/review_convergence.py` | CLI helper (not settings-wired) | ADVISORY (exit 0 = REDISPATCH, exit 1 = CONVERGED; never exits 2) | N | -- | `.claude/state/review-convergence.json` | P2.1/P2.2 convergence gate the review skills CONSULT before re-dispatching a kind: `should-redispatch <todo>#<section> <kind>` returns CONVERGED (skip) when the kind's reviewed files did not move since its last verdict, else REDISPATCH; `record ...` stores a kind's verdict fingerprint. Per-kind scope (P2.2): adversarial/perf/re-adversarial fingerprint SOURCE only, consistency/design SOURCE+TODO, so a docs/TODO-only fix converges the source-only kinds. Fail-open (unknown kind / git error -> REDISPATCH) -- can only skip a redundant review, never suppress a needed one. `--selftest`. **T3-3 (2026-07-28): every decision is now LOGGED** to `offload-events.jsonl` as `converged` / `redispatch`, and `offload-report.py` prints the suppression ratio. Without it the gate's value was unmeasurable in exactly the way the agent cache's was (155 stores / 0 hits, unnoticed). BOTH outcomes are logged deliberately: a suppression count alone cannot distinguish "working" from "never consulted", and the report says so when it sees 0/N. Logging is best-effort and never changes a verdict. |
| xref_dispatch_reminder | `.claude/hooks/xref_dispatch_reminder.py` | PostToolUse (Bash/Grep/Read/Glob) | REMINDER | N | -- | `.claude/state/xref-scan.json` | Counts DISTINCT foreign TODO-NN numbers in tool inputs while an implement-todo-section pass is live; at 3+ with no fresh xref-dependency-mapper dispatch, reminds ONCE per pass (step 2 doctrine was text-only: 0 dispatches in the 20h 2026-07-02 run). Never blocks. `--selftest`. |
| slice_read_reminder | `.claude/hooks/slice_read_reminder.py` | PostToolUse (Read) | REMINDER | N | -- | `.claude/state/read-history.json` | Whole-file RE-read of a > 32 KB file within 30 min of a prior read (no offset/limit) -> reminds once per path per window that a slice read satisfies the Edit freshness gate (measured: active TODO fully re-read 59x, a 3216-line source 40x in one run). First full reads and slice reads never warn. `--selftest`. |
| stop_audit | `.claude/hooks/stop_audit.py` | Stop | STATE | N | -- | -- | At session-stop, walks transcript for "I will run X / I should invoke X" promises against enforcement-relevant skill names that never had a matching tool call within 5 turns; appends to `.claude/state/acknowledged-but-skipped.log`. Also flags TODO `[ ]`->`[x]` flips with no `superpowers:verification-before-completion` invocation. |
| subagent_audit | `.claude/hooks/subagent_audit.py` | SubagentStop | STATE | N | -- | -- | Records `{ts, subagent_type, duration_ms, tool_uses_total}` to `.claude/state/subagent-log.jsonl`. Flags runaway subagents (> 30 tool calls or > 10 min) into the same skip-log. |
| pre_compact_flush | `.claude/hooks/pre_compact_flush.py` | PreCompact | SIDE-EFFECT | N | -- | -- | TODO-08 §16: marks every active entry in `.claude/state/skill-progress.json` as `compaction_orphaned: true` (with `orphan_ts_ns` + `orphan_reason`) so post-compaction `skill_step_observer` and `section_commit_gate` skip them. Idempotent. Then snapshots every `.claude/state/*.json` into `.claude/state/.compaction-snapshots/<ts>/` (retains 3 most recent). |
| tool_history_writer | `.claude/hooks/tool_history_writer.py` | PostToolUse `*` | STATE | N | -- | -- | Appends `{event, tool_name, tool_use_id, ts_ns, duration_ms, success, target}` to `.claude/state/tool-history.jsonl` per tool call, plus `{offset, limit, bytes}` on **Read** (added 2026-07-30). The read EXTENT is what makes re-read waste sizeable: without it a `Read(offset, limit)` slice and a whole-file read were indistinguishable, so the only possible estimator priced every read at full file size and reported re-read waste at **139.4% of the run's own cache-read** -- larger than the quantity it is a share of. `cost-summary.py` now declines to size a run whose reads carry no extent rather than substituting a guess. `target` is the primary input identifier (file_path / pattern / first 240 chars of command), added by TODO-08 partial-enforcement heuristics so downstream gates can answer "was a todo/**/*.md Read before the first src/ Edit?" without re-scanning the transcript. Live-rotates at 10 MiB to `.1`; SessionStart truncates if older than 7 days. |
| overnight_guard | `.claude/hooks/overnight_guard.py` | SessionStart (`session-start`), UserPromptSubmit (`prompt`), Stop (`stop`) | BLOCK (Stop only) | N | -- | `overnight_guard.py pause/clear "<reason>"` | Overnight TODO-run guard for `/overnight-todo-runner` and the overnight-runner plugin. Tracks active run state in `.claude/state/overnight-run.json`; the Stop handler exits 2 (BLOCK) between section ships so the agent continues to the next `[ ]` section instead of final-answering; session-start/prompt handlers re-inject run context. Halt-on-error doctrine: `pause` with diagnosis on hard failure, never skip past. (Superseded by `run_phase_guard` for headless unattended runs; retained as interactive fallback pending retirement.) |
| run_phase_guard | `.claude/hooks/run_phase_guard.py` | PreToolUse (`pretool`, `Skill\|AskUserQuestion`), Stop (`stop`) | BLOCK | N | -- | `run_phase_guard.py clear "<reason>"` | Overnight-sequencer no-deviation phase machine. PreToolUse hard-blocks `AskUserQuestion` and any sequence skill called out of its phase; the armed marker (`.claude/state/sequencer-armed`) redirects the headless launch onto `overnight-sequencer` before the run is active. Stop exits 2 until FIXPOINT so an unattended run never voluntarily exits the queue. State: `.claude/state/sequencer-run.json` (run cursor only; deferrals live in the TODO files). CLI drives phase transitions; `selftest`. On a verified `fixpoint` it also runs the stranded-deferral GATE (`scripts/overnight/stranded_deferrals.py --gate`, P6.3 -- promoted from advisory 2026-07-27 after a 10-item hand sample found 0 false positives): fixpoint is REFUSED while any cross-TODO `[/]` item whose owner section has shipped lacks a disposition, because the section oracle cannot see items INSIDE a stamped section and would otherwise declare the OS complete with runnable work parked. Cleared per item via `--dispose <key> --action <reopen|done|park> --reason '<why>'`; `park` is always legal so the gate forces a decision but can never wedge a run, and it fails OPEN on any infrastructure error. |
| sequencer_triage | `.claude/hooks/sequencer_triage.py` | (CLI helper, not a wired hook) | HELPER | N | -- | -- | Triage/traversal oracle over `build/todo-cache.json` + Verified-stamp scan: classifies each file/section DONE / DONE_UNSTAMPED / NEEDS_WORK and picks the next file in numeric traversal order (`--next` / `--classify` / `--summary` / `--selftest`). Skips non-impl doctrine files (INDEX.md, the runner-doctrine file). Used by the overnight-sequencer skill as the cursor source of truth. |

## Plugin Hooks (auto-loaded)

These hooks ship inside installed plugin caches under `~/.claude/plugins/cache/` and fire alongside our `.claude/settings.json` hooks. They are NOT edited by this repo; listed here so `audit-hooks.sh` can enumerate the full hook surface.

### `superpowers@claude-plugins-official` 5.0.7

`hooks/hooks.json`:

| Event | Matcher | Command | Purpose |
|---|---|---|---|
| SessionStart | `startup\|clear\|compact` | `${CLAUDE_PLUGIN_ROOT}/hooks/run-hook.cmd session-start` | Loads the superpowers session-start primer (skill catalog reminder, instruction-priority recap). |

### `codex@openai-codex` 1.0.2

`hooks/hooks.json`:

| Event | Matcher | Command | Purpose |
|---|---|---|---|
| SessionStart | -- | `node ${CLAUDE_PLUGIN_ROOT}/scripts/session-lifecycle-hook.mjs SessionStart` | Codex Companion session bootstrap (state reset). |
| SessionEnd | -- | `node ${CLAUDE_PLUGIN_ROOT}/scripts/session-lifecycle-hook.mjs SessionEnd` | Codex Companion teardown. |
| Stop | -- | `node ${CLAUDE_PLUGIN_ROOT}/scripts/stop-review-gate-hook.mjs` | Optional stop-time review gate (can be toggled via `/codex:setup`). 900s timeout. |

### `explanatory-output-style@claude-plugins-official` 1.0.0

`hooks/hooks.json`:

| Event | Matcher | Command | Purpose |
|---|---|---|---|
| SessionStart | -- | `bash ${CLAUDE_PLUGIN_ROOT}/hooks-handlers/session-start.sh` | Injects the explanatory-mode primer (the `Insight` block instructions) at session start. |

### `feature-dev@claude-plugins-official` (unknown version)

No `hooks/hooks.json` shipped under this plugin's installPath. Plugin contributes skills + commands + agents only. Listed here so audit-hooks.sh can recognize the absence as authorised, not drift.

### `chromemcp@rizonetech` 0.1.2

No `hooks/hooks.json` shipped. Plugin contributes the ChromeMCP browser-automation skills + MCP server wiring only. (Note: ChromeMCP is forbidden in overnight runs -- Impossible OS uses its own smoke-test infrastructure.)

### `overnight-runner@rizonetech` 0.1.3

No `hooks/hooks.json` shipped. Plugin contributes the overnight-runner skills (start/schedule/status) + launch scripts; the repo-side guard hook it relies on is `.claude/hooks/overnight_guard.py` (see the SessionStart/UserPromptSubmit/Stop table above), wired via `.claude/settings.json`, not via plugin hooks.

### `frontend-design@claude-plugins-official` (unknown version)

No `hooks/hooks.json` shipped. Plugin contributes the frontend-design skill only.

### `skill-creator@claude-plugins-official` (unknown version)

No `hooks/hooks.json` shipped. Plugin contributes the skill-creator skill only.

### `claude-md-management@claude-plugins-official` 1.0.0

No `hooks/hooks.json` shipped. Plugin contributes the revise-claude-md / claude-md-improver skills only.

### `desktop-commander@claude-plugins-official` (unknown version)

No `hooks/hooks.json` shipped. Plugin contributes the desktop-commander MCP server (filesystem + process tools) only. Listed here so audit-hooks.sh can recognize the absence as authorised, not drift.

### `code-modernization@claude-plugins-official` (unknown version)

No `hooks/hooks.json` shipped. Plugin contributes the legacy-analyst / business-rules-extractor / security-auditor / test-engineer / architecture-critic agents only. Listed here so audit-hooks.sh can recognize the absence as authorised, not drift.

### `claude-code-setup@claude-plugins-official` (unknown version)

No `hooks/hooks.json` shipped. Plugin contributes Claude Code setup/config helper skills + commands only. Listed here so audit-hooks.sh can recognize the absence as authorised, not drift.

### `php-lsp@claude-plugins-official` (unknown version)

No `hooks/hooks.json` shipped. Plugin contributes a PHP language server only (checked 2026-11-06: LICENSE and README, no hooks file).

### `commit-commands@claude-plugins-official` (unknown version)

No `hooks/hooks.json` shipped. Plugin contributes commit slash-commands only. Listed here so audit-hooks.sh can recognize the absence as authorised, not drift.

### `plugin-dev@claude-plugins-official` (unknown version)

No `hooks/hooks.json` shipped. Plugin contributes the agent-creator / plugin-validator / skill-reviewer agents + plugin-dev skills only. Listed here so audit-hooks.sh can recognize the absence as authorised, not drift.

### `remember@claude-plugins-official` 0.33.0

`hooks/hooks.json`:

| Event | Matcher | Command | Purpose |
|---|---|---|---|
| SessionStart | -- | `bash ${CLAUDE_PLUGIN_ROOT}/scripts/session-start-hook.sh` | Loads the `.remember/` persistent-memory primer (now/today/recent/archive/core buffers) at session start. |
| UserPromptSubmit | -- | `bash ${CLAUDE_PLUGIN_ROOT}/scripts/user-prompt-hook.sh` | Injects the current timestamp on every prompt submission so the session knows the wall-clock time. Added by the plugin in the 0.7.3 -> 0.8.6 upgrade; enumerating it here is what check 5 of `scripts/audit-hooks.sh` requires. |
| PostToolUse | -- | `bash ${CLAUDE_PLUGIN_ROOT}/scripts/post-tool-hook.sh` | Appends to the `.remember/` rolling history buffer after tool calls. |
| SessionEnd | -- | `bash ${CLAUDE_PLUGIN_ROOT}/scripts/session-end-hook.sh` | Flushes any unsaved session history to `.remember/now.md` when the session ends, ignoring the save cooldown. Added by the plugin in the 0.8.6 -> 0.33.0 upgrade (found by `scripts/audit-hooks.sh` 2026-09-27). |

### `cloudflare@cloudflare` 1.0.1

No `hooks/hooks.json` shipped. Plugin contributes Cloudflare skills, rules and MCP server wiring only (installed 2026-09-27).

### `conclave@conclave-marketplace` 0.1.1

`hooks/hooks.json` names one interface module (`register.tsx`) and no command hook. It draws the Conclave pane from the JSON `scripts/conclave-pane.py` prints, refreshed every 60 seconds.

### `bosun@bosun` 0.1.0

`hooks/hooks.json` names one interface module (`register.tsx`) and no command hook. It shows the build queue (`bosun status --json`) as a status line and a pane, and notices, never blocks, a full build or suite started without `bosun run`. It does nothing in an unattended session.

### `footer@bosun` 0.1.1

`hooks/hooks.json` names one interface module (`register.tsx`) and no command hook. In a terminal it draws every plugin's notice above the status line, with a space after the sign; it runs no command and blocks nothing (installed 2026-12-23).

### `heliograph@heliograph` 0.1.0

`hooks/hooks.json` names one interface module (`register.tsx`) and no command hook. It prompts an open window when new Heliograph work arrives for it (`helio wait`, then `helio given`) and shows the lane's jobs and messages in a pane. The messages themselves still come through `heliograph_inbox.py`.

> Plugin selection lives at `~/.claude/plugins/installed_plugins.json`. The retired `firecrawl@claude-plugins-official` plugin was uninstalled 2026-04-27. When installing or removing a plugin, add or remove the matching `### <name>@<marketplace>` subsection here in the same commit; `audit-hooks.sh` cross-checks the plugin index against the subsection headings.

## Wrap.sh eligibility quick reference

`wrap.sh <hook> <markers>` is a POSIX-shell prefilter that exits 0 immediately when none of the markers appear in the JSON payload. It saves ~25-35 ms of `python3` cold-start per non-matching tool call. Eligibility rules from `.claude/hooks/wrap.sh` header:

- Eligible (REMINDER hooks with cheap, accurate marker substrings; markers MUST cover every routing prefix the hook itself checks): `domain_quality_router` (`src/`, `include/kernel/`, `user/`), `skill_pipeline_reminder` (six gated skill names), `codex_review_reception_reminder` (`adversarial-review`), `todo_edit_reminder` (`todo/`), `test_wiring_reminder` (`src/kernel/test/`), `skill_claudemd_sync_reminder` (`.claude/skills/`).
- Ineligible: every BLOCK hook, every STATE hook, the alias-aware post-commit smoketest pair (the substring prefilter cannot replicate the `git -c alias.X='...' X` classifier in `section_commit_gate._bash_is_git_commit`), and `todo_graph_auto_rewrite` (the validator runtime dwarfs the prefilter saving).

When adding a new hook, default to direct `python3 <hook>` invocation; promote to `wrap.sh` only after confirming the hook is a pure REMINDER and that its triggering payloads contain a stable, distinctive substring.

## Exit-code policy (BLOCK hooks)

Every hook in this directory whose intent is to BLOCK on a policy violation MUST exit with code `2` (NOT `0`-with-stderr -- the latter silently passes; see [claude-code Issue #19561](https://github.com/anthropics/claude-code/issues/19561)). The cleaner 2026 alternative is to emit a `{"permissionDecision":"deny", ...}` JSON envelope; hooks taking that path declare it via a top-of-file `# block-via: permissionDecision` comment so `scripts/audit-hooks.sh` can allowlist the path. As of this manifest's writing, every BLOCK hook in this repo uses `sys.exit(2)`.

## Drift checks

`bash scripts/audit-hooks.sh` enumerates the full hook surface and reports drift in any direction:

1. Every file under `.claude/hooks/*.py` and `.claude/hooks/*.sh` has a row in this manifest.
2. Every manifest row points at an existing file.
3. Every command in `.claude/settings.json` references a path that resolves to a hook in this manifest (or is a documented inline command).
4. Every BLOCK hook's stderr-write path ends in `sys.exit(2)` (or carries the `# block-via: permissionDecision` opt-in marker).
5. Every plugin under `~/.claude/plugins/installed_plugins.json` has its `hooks/hooks.json` enumerated under "Plugin Hooks".

Run `bash scripts/audit-hooks.sh` after editing this manifest, after editing settings.json, or after installing/removing a plugin.
