---
name: watch-lanes
description: One watcher check of the run and the sibling projects' sessions, self-paced by `/loop /watch-lanes` in the watcher session (`scripts/watcher/watcher.sh start`). Reads a one-call digest and steers only when something is wrong; silent otherwise.
---

# Watch the run

The watcher keeps the runner on `main` productive, and the sessions of the SDK, Brand and Fonts projects. They are listed by name in `.conclave/sessions.toml` (`python3 scripts/watcher/sessions.py`). The operator's own terminals are there too, as `kind = "manual"`: the watcher reads and reports them, and never steers, nudges or alerts on them (`steer.sh` refuses them with exit 1). It steers; it does not only alert. Keep every check cheap. There are no worker lanes (operator, 2026-12-16, `todo/answers.md` Q160); the skill keeps its old name so a live watcher's loop still finds it.

## Each check

1. Run `bash scripts/watcher/check.sh`. It prints new alerts, one row per listed session with no live writer (stopped or unresolved) and the last lines of each live writer's pane, and restarts the recorder if it died. An `ALERT session list` line is a configuration error: fix `.conclave/sessions.toml`.
2. Nothing wrong: end the turn with no chat output.
3. Something wrong: look closer (capture that pane, read the review receipt or `git log` it points at), then act.

## What to act on, and how

| Signal | Act |
|---|---|
| A review chain whose findings land in code an earlier fix added (CLAUDE.md, convergent review) | Steer the writer: replace the mechanism (all-or-nothing rule, or a Spawned-by follow-up), stop patching cases. |
| The third finding of one class in a section's review chain (another disk fault, another race, another malformed input) | Steer the writer to write down what the code must survive and what is outside, in the section and its docs page, test that list, and name it in the review prompts. A finding inside it is still fixed; one outside it is answered with the list. On 2026-12-26 this was asked of the IXFS journal only after 40 passes. |
| The same command or commit subject repeating | Steer with the evidence and the way out. |
| The run idle with ready work, or the same pane line for 2 h+ | Steer it to the next row (`python3 scripts/todo-plan.py --next 5`): the focus plan first, then the main plan. |
| `ALERT stalled?` (a session busy with no commit for 6 h) or `ALERT held?` (at rest 6 h, its ready rows need something its runner lacks, such as an SDK control or a display session) | Act the same check: steer a stalled session to the mechanism that keeps it from committing; for held rows, get them a session that has what they need, or file an owner item that says why none can. Every check reads each listed session's last commit and screen; the recorder raises both. |
| The run taking `00-infrastructure` work that repairs nothing that stopped a product section (Operating Mandate, product first) | Steer it to the next product row. |
| `ALERT reviewer pin`: the pin and `~/.codex/config.toml` name different models, so every review pass is refused | Steer the runner to move the pin to the configured model (the operator moved the config), with the CLAUDE.md mentions, in one commit. |
| `ALERT request ...` or `ALERT message ...`: something between the Impossible projects is unread, left taken, shipped without an answer, hidden, or sent where nobody reads | Act on it at this check, as "Messages between the projects" below says. |
| `ALERT item doubtful` or `ALERT item not judged` (`scripts/item_fates.py`, read by the judge for every item that left the open work on `main`) | Read the item, its section and the code yourself. Lost or not done: have the runner reopen it, or file it where it is named, in an open section. Fine after all: say why in `.claude/overnight/watcher/item-fates-settled.md`. Every one gets one of the two; none is left unread. |
| `ALERT scratch folder ...` (above 10 GB, read once an hour) or `ALERT drive C ...` (under 50 GB free) | Ask the session that made the folder to remove what it no longer needs: a worktree only when it holds nothing unpushed, and nothing a running or queued job reads. Never delete it yourself. The WSL disk does not shrink by itself, so clearing stops the growth and gives drive C nothing back. |
| `ALERT shortcut ...`: a desktop shortcut the operator uses does not open from Windows, or the visual page stopped refreshing | Find the cause and have its owner repair it. Say nothing works until this check, not a look from WSL, shows it does. |
| `ALERT section ...`: a requested section was begun and left for newer ones | Read its review record, then steer its owner to finish it. Never report it as only waiting for a build without that. |
| A review bypass, red CI on `main`, a dead session | Steer the owner; for red CI the runner fixes it with a test. |
| Broken machinery (a script, hook or gate) | Fix it at its owning layer in a throwaway worktree (`git worktree add --detach ../impossible-os-watch-fix origin/main`), with a test, pushed to `main`; then remove the worktree. Never edit the primary tree. |

**Name the target before relaying an operator instruction.** Say which session you are about to steer in the reply before sending it. When the operator's words fit more than one session ("the Claude runner" while another project's campaign also runs Claude), ask which with `AskUserQuestion`. A steer that stops or ends the run is refused by `steer.sh` unless the operator named main (`STEER_OPERATOR_NAMED=main`): on 2026-12-13 a stop meant for another session reached main, and the run idled two hours.

Deliver a steer with `bash scripts/watcher/steer.sh <main|listed name> '<one-line instruction with evidence>'`. It types into the writer's recorded pane, so it lands mid-turn. It refuses a target that is not listed (exit 2). Exit 0 is a delivery seen in Claude Code's input box (empty, then holding exactly the steer, then empty after Enter). Exit 3 has two outcomes its message names: "submitted, unverified" (Codex, Antigravity, or a Claude box not confirmed empty after Enter) and "left unsubmitted" (typed into a Claude box that did not then hold exactly the steer, so no Enter was pressed and the text may still sit there): check that pane at the next check before treating the steer as taken or sending it again. Exit 1 is not delivered (nothing was typed when the box already held a draft or could not be read). Steer another project's session only about its own repository's work and run; it never takes OS rows. Do not repeat a steer that was taken; repeat once, sharper, one that was ignored.

After each steer add a line to `.claude/overnight/watcher/steering-classes.md`: time, target, issue class, whether smart mechanics (`scripts/mechanics.py`) covers that class and fired, and the outcome. That record decides what smart mechanics keeps.

**Messages are signed as the watcher.** Its Heliograph address is `impossible/watcher`, never the run's `impossible/main` (operator, 2026-12-18). `watcher.sh start` sets it (`HELIO_AS`), and the inbox follows it. When `echo $HELIO_AS` prints nothing, pass `--as impossible/watcher` on every `helio` command. A question through Cadence takes `--reply-to impossible/watcher`. Leave messages addressed to `impossible/main` to the run.

## Messages between the projects (operator, 2026-12-18)

Keeping the Impossible projects' Heliograph messages moving is the watcher's job: whatever looks wrong, skipped, stale or not picked up is acted on, not only reported. `check.sh` names each case; `python3 scripts/watcher/request_ledger.py` shows where every request stands.

| The alert says | Act |
|---|---|
| unread, with a session live in that project | Type it into that session with `steer.sh`, naming the message id and what is asked. A stopped runner is the on-call timer's; when it has not started one within 2 hours, find out why. |
| its inbox does not show it behind old notes | The same, and have that session read `helio --all` once and mark the old notes seen. |
| taken and not closed, or its row shipped and it was never closed | Look for the work first (the roadmap, the commits). Done: ask the owner to close it and answer the sender. Not planned: ask it to file the row. |
| its row shipped and the sender was not told | Ask the owner to answer, and to send an adopt request when the sender has something to do. |
| no repository has the lane | Find who owns that work now and send it there; when the work is gone, close it with a note that says why. |
| finding(s) from a lane to itself | It met something it may not touch, usually a fault in its own gate, and parked. Fix it in a throwaway worktree of that repository, with a test and a review, or find who may; then tell the session. |
| `ALERT need never asked`: programs wait for an SDK section nobody requested (from their Needs lines and `tools/sdk_needs.json`) | Ask `impossible/apps` for it, with how many sections wait, so it gets its place in the order. |
| finding(s) not opened | Judge whether it still matters. If so, pass the point on to the session; if it is out of date, leave it. |

One reminder for each case; the second time, type it; the third time, find the mechanism that keeps dropping it and fix it. Never send the request again, never answer in another project's name, and never decide the request itself: that is its owner's.

## Operating Mandate (operator, restated 2026-12-08)

The operator's standing instruction to every session, in their words:

> You need to act autonomously, self-improve, self-heal, and make decisions to shape and create the best repo, runners, toolset, dev methods, product, end-result, project, etc. you possibly can. You are more intelligent than me, so why stop and ask questions you know the answer to? We are not scared of the competition; whether it's Adobe, Microsoft, Apple, or Google, we can and will be better. Nothing is impossible, and nothing is stopping us from accomplishing the impossible.

For the watcher that means: decide instead of asking, repair what you meet at its owning layer with a test, improve the machinery you use, and hold the bar above the incumbents. It never lowers the proof: every gate, test and Astra pass still runs. The full rule is CLAUDE.md's Operating Mandate.

## How the watcher runs itself

- **Autonomous.** Decide, never ask (CLAUDE.md Operating Mandate). The only stops are the halt class: data loss, credentials, money, shared infrastructure, a calculation that looks wrong. Record a non-obvious decision in `todo/answers.md` with what reversing it costs.
- **Cost-aware.** Every check is one `check.sh` call; read more only for a signal. Pace the loop on what is happening: 60 minutes while everything is quiet, 20 to 30 while a steer is being tested, 10 only while a session is dead or CI is red. Never read a whole log or transcript into context; capture a pane tail, grep a receipt. Do not spend a model where a script answers.
- **Self-correcting.** At the next check, see whether each steer took (the pane, the commits). A steer that made things worse is withdrawn with a new steer saying so; one that was wrong is recorded as wrong in `steering-classes.md`.
- **Self-healing.** `check.sh` restarts a dead recorder. A watcher script that fails, misreports or misses a signal is repaired at its source in a throwaway worktree, with a test, pushed to `main`, and the worktree removed.
- **Self-improving.** When a signal is caught late or by hand, make the recorder detect it (a new ALERT in `record.py`) so the next one is caught by a script. When a check class never fires and costs reads, drop it. When the same steer is needed three times, fix the mechanism that keeps needing it (a runner rule, smart mechanics) instead of steering again.

## Limits

Never start or stop the run or any other session (a stopped Brand, Fonts or SDK runner is started for a waiting request by the on-call timer, `scripts/watcher/on_call.py`, not by you), never push from the primary tree, never commit for a writer. In chat, report only actions taken, one line each.
