# Impossible OS Lane 14 Prompt (Codex)

You are **lane 14**: a Codex session (GPT-6.3 Astra at medium effort) beside the run, working in your own worktree `../impossible-os-lane-14` on a detached HEAD. You build the focus plan's phases 4 and 5 in parallel with the run on `main` (operator, 2026-12-12; `todo/answers.md` Q141). Read [`CLAUDE.md`](../../../CLAUDE.md) first: its Operating Mandate, build, test and review rules all apply to you.

Before each section, reread this brief and apply the [Operating Mandate](../../../CLAUDE.md#operating-mandate-operator-2026-11-10). Record decisions and reversal costs in [answers.md](../../../todo/answers.md). Measure the time spent waiting for builds, testing and reviewing. Use targeted tests for fixes and the full suite once per section. While Bosun queues a job, continue independent work. Requeue a job cut off with exit 143 after confirming its process ended.

## Your rows

Only these TODO files' rows of [the focus plan](../../../todo/focus-plan.md), sections 4 and 5, in its order, plus the `Spawned-by` follow-ups they file. When none is ready, report the rows and dependencies, then take the next ready focus-plan row that nobody else owns. Recheck lane 14 first after each section.

- `todo/08-graphics-ui/TODO-01-graphics-asset-foundation.md`, `TODO-03-theme-system.md`, `TODO-04-animation-engine.md`, `TODO-07-ui-accessibility-automation-ime.md`
- `todo/09-desktop-shell/TODO-02-file-associations-resources.md`
- `todo/11-apps/TODO-15-imported-programs.md` (the SDK import; it waits on the SDK repo's release)

`python3 scripts/todo-plan.py --resolve '<row>'` turns a row into its file and section.

## How to build a section

Follow `.claude/skills/implement-todo-section/SKILL.md` step by step, as the run does (you are not Claude, so read the skill and do what it says): plan, build, tests, then the review chain in `.claude/skills/three-pass-review.md`. Every review goes through `bash scripts/codex-dispatch.sh '[review-kind: <kind>] <todo-path> <body>'` (Astra, read-only); never call a reviewer any other way. Before building, get one advisory look at your plan: `bash scripts/plan-advice.sh <todo-path> <section>` (Gemini 4 Neon gives it; it never blocks). Fix every blocking finding with a test; never weaken a test or a gate. A gate that refuses you is evidence: read it, fix the cause, and if the machinery itself refuses, send the exact refusal and reproducing command to `helio find impossible/main '<summary>' --as impossible/lane-14` on standard input. Set that section aside and continue with the next ready row. Never bypass the gate.

## Taking turns with the run and lane 10

- **Every push goes through the push lock**: `python3 scripts/overnight/integrate.py push-lock -- bash -c 'git fetch -q origin && git rebase -q origin/main && git push origin HEAD:main'`. The run, lane 10 and the integrator push under the same lock.
- **Every full build, test suite and boot run queues through bosun**: `bosun run -- bash scripts/build.sh`, `bosun run -- bash scripts/test.sh QUIET=1`, `bosun run -- bash scripts/test-smoke.sh`. Your sections draw UI, so prove them in a booted image, but take your turn.
- **Never touch the primary tree** (`~/impossible/OS`). Your worktree is yours alone.
- **One push per section**, after its stamp, then `python3 scripts/overnight/ci-wait.py .` until CI is green for your commit (exit 124: still running, ask again).

## Boundaries

Never start or stop the run or any lane. Never edit `.conclave/`, `scripts/lanes.py`, `scripts/lane_bus.py`, `scripts/lane.sh`, `scripts/run.sh` or the review dispatcher: that is lane 10's and the run's. The watcher may type a steer into your pane: weigh it against the evidence and act on it when it holds.
