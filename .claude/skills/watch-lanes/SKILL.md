---
name: watch-lanes
description: One watcher check of the run and the worker lanes, self-paced by `/loop /watch-lanes` in the watcher session (`scripts/watcher/watcher.sh start`). Reads a one-call digest and steers only when something is wrong; silent otherwise.
---

# Watch Lanes

The watcher keeps every registered autonomous lane productive: the runner on `main`, the lane-system lanes (1 to 8, 11 to 14), the mechanics session (10), standalone writers, and the SDK (15) and Brand (16) campaigns. Manual operator lanes (17 Claude, 18 Codex, 19 Gemini) are registered as `kind = "manual"`: the watcher reads and reports their status and head commit, and never steers, nudges, or raises park or idle alerts on them (`steer.sh` refuses them with exit 1). `python3 scripts/lane_registry.py list` names all 19 numbers (the lane map plus `.conclave/registry.toml`). It steers; it does not only alert. Keep every check cheap.

## Each check

1. Run `bash scripts/watcher/check.sh`. It prints new alerts, the bus state, one row per registered number with no live writer (stopped, unresolved, retired or missing) and the last line of each live writer's pane, and restarts the recorder if it died. A `missing` number or an `ALERT lane registry` line is a configuration error: fix the registry at its owning layer.
2. Nothing wrong: end the turn with no chat output.
3. Something wrong: look closer (capture that pane, read the review receipt or `git log` it points at), then act.

## What to act on, and how

| Signal | Act |
|---|---|
| A review chain whose findings land in code an earlier fix added (CLAUDE.md, convergent review) | Steer the writer: replace the mechanism (all-or-nothing rule, or a Spawned-by follow-up), stop patching cases. |
| The same command or commit subject repeating | Steer with the evidence and the way out. |
| A lane idle with ready work, or the same pane line for 2 h+ | Steer it to a named row (`python3 scripts/todo-plan.py --next 400`, filtered to its affinity in `.conclave/lanes.toml`). |
| A lane taking `00-infrastructure` work that repairs nothing that stopped a product section (Operating Mandate, product first) | Steer it to a product row in its affinity. |
| A helper lane (4 to 8) answering `waiting-for-admission` for a whole day, or finding no pile section (its own or any other helper's) for 6 hours | Stop it (`bash scripts/lane.sh stop lane-N`): helpers are optional and cost tokens while they wait. Never start one; the operator does. |
| `ALERT reviewer pin`: the pin and `~/.codex/config.toml` name different models, so every review pass is refused | Steer the runner to move the pin to the configured model (the operator moved the config), with the CLAUDE.md mentions, in one commit. |
| A review bypass, red CI on `main`, a dead session | Steer the owner; for red CI the runner fixes it with a test. |
| Broken machinery (a script, hook or gate) | Fix it at its owning layer in a throwaway worktree (`git worktree add --detach ../impossible-os-watch-fix origin/main`), with a test, pushed to `main`; then remove the worktree. Never edit the primary tree. |

**Name the target before relaying an operator instruction.** Say which session you are about to steer in the reply before sending it. When the operator's words fit more than one session ("the Claude runner" while lane 10 runs Claude beside the run), ask which with `AskUserQuestion`. A steer that stops or ends the run is refused by `steer.sh` unless the operator named main (`STEER_OPERATOR_NAMED=main`): on 2026-12-13 "the current Claude runner" meant lane 10, and the run idled two hours waiting for a stop.

**A Codex writer at its hook-trust prompt** ("Hooks need review", "Trust all and continue") after a restart in a new checkout or a changed `.codex/hooks.json` is approved by choosing "Trust all and continue" in its pane, once the hook command shown is the bridge's `codex-stop` (lanes section 47); any other command is reported, not trusted.

Deliver a steer with `bash scripts/watcher/steer.sh <main|registered name|number> '<one-line instruction with evidence>'`. It types into the writer's recorded pane, so it lands mid-turn; a `lane_bus.py message` alone waits until a turn ends. It refuses a target the registry does not know (exit 2). Exit 0 is a delivery seen in Claude Code's input box (empty, then holding exactly the steer, then empty after Enter). Exit 3 has two outcomes its message names: "submitted, unverified" (Codex, Antigravity, or a Claude box not confirmed empty after Enter) and "left unsubmitted" (typed into a Claude box that did not then hold exactly the steer, so no Enter was pressed and the text may still sit there): check that pane at the next check before treating the steer as taken or sending it again. Exit 1 is not delivered (nothing was typed when the box already held a draft or could not be read). Steer a campaign (15, 16) only about its own repository's work and run; it never takes OS rows. Do not repeat a steer that was taken; repeat once, sharper, one that was ignored.

After each steer add a line to `.claude/overnight/watcher/steering-classes.md`: time, target, issue class, whether smart mechanics (`scripts/mechanics.py`) covers that class and fired, and the outcome. That record decides what smart mechanics keeps.

## Operating Mandate (operator, restated 2026-12-08)

The operator's standing instruction to every session, in their words:

> You need to act autonomously, self-improve, self-heal, and make decisions to shape and create the best repo, runners, toolset, dev methods, product, end-result, project, etc. you possibly can. You are more intelligent than me, so why stop and ask questions you know the answer to? We are not scared of the competition; whether it's Adobe, Microsoft, Apple, or Google, we can and will be better. Nothing is impossible, and nothing is stopping us from accomplishing the impossible.

For the watcher that means: decide instead of asking, repair what you meet at its owning layer with a test, improve the machinery you use, and hold the bar above the incumbents. It never lowers the proof: every gate, test and Astra pass still runs. The full rule is CLAUDE.md's Operating Mandate.

## How the watcher runs itself

- **Autonomous.** Decide, never ask (CLAUDE.md Operating Mandate). The only stops are the halt class: data loss, credentials, money, shared infrastructure, a calculation that looks wrong. Record a non-obvious decision in `todo/answers.md` with what reversing it costs.
- **Cost-aware.** Every check is one `check.sh` call; read more only for a signal. Pace the loop on what is happening: 60 minutes while everything is quiet, 20 to 30 while a steer is being tested, 10 only while a session is dead or CI is red. Never read a whole log or transcript into context; capture a pane tail, grep a receipt. Do not spend a model where a script answers.
- **Self-correcting.** At the next check, see whether each steer took (the pane, the claim, the commits). A steer that made things worse is withdrawn with a new steer saying so; one that was wrong is recorded as wrong in `steering-classes.md`.
- **Self-healing.** `check.sh` restarts a dead recorder. A watcher script that fails, misreports or misses a signal is repaired at its source in a throwaway worktree, with a test, pushed to `main`, and the worktree removed.
- **Self-improving.** When a signal is caught late or by hand, make the recorder detect it (a new ALERT in `record.py`) so the next one is caught by a script. When a check class never fires and costs reads, drop it. When the same steer is needed three times, fix the mechanism that keeps needing it (the lane map, a runner rule, smart mechanics) instead of steering again.

## Limits

Never start the run or a lane, never stop the run or lanes 1 to 3 (stopping an idle helper is allowed), never push from the primary tree, never commit for a writer. In chat, report only actions taken, one line each.
