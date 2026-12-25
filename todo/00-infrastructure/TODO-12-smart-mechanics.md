---
schema_version: 1
id: smart-mechanics
domain: 00-infrastructure
status: active
title: "TODO-12 -- Smart Mechanics"
---

# TODO-12 -- Smart Mechanics

> **Goal:** Smart mechanics: the narrow Conclave-judge questions the review dispatcher and the runner ask (one-pass, the design gate, the spiral detector, review scope, duplicate sections, parks, loops), their replays, and the judge's keys and providers.

> **Moved:** these sections were sections of [TODO-08 -- Automation Hardening](TODO-08-automation-hardening.md) until 2026-12-04, when the operator split that file by subject; their old numbers are in the table below and every reference was rewritten.

## Inputs

- [TODO-08-automation-hardening.md](TODO-08-automation-hardening.md) -- the automation file these sections came from

## Implementation Order

| ⭐  | Order | Section | Deliverable                                                                                                  | Depends On      | Status |
| --- | :---: | :-----: | ------------------------------------------------------------------------------------------------------------ | --------------- | :----: |
| ⭐  |   1   |   §1    | A repeated finding dispatches a redesign pass                                                                | TODO-08 §70     |  [ ]   |
| ⭐  |   2   |   §2    | Smart mechanics: dispatcher gates and the judge uses                                                         | §1, TODO-11 §14 |  [/]   |
| ⭐  |   3   |   §3    | The stateless spiral detector and section 2's missing passes                                                 | §2, TODO-08 §77 |  [/]   |
| ⭐  |   4   |   §4    | Smart mechanics use 4b: the judge pre-reads each worker diff before it is integrated                         | TODO-11 §16     |  [/]   |
| ⭐  |   5   |   §5    | The spiral detector's threshold                                                                              | §3              |  [x]   |
| ⭐  |   6   |   §6    | Spiral detector: closing review passes                                                                       | §3              |  [/]   |
| ⭐  |   7   |   §7    | Spiral detector: heartbeat round and plan passes still owed                                                  | §6              |  [ ]   |
| ⭐  |   8   |   §8    | Each judge use names its key and its providers                                                               | §2              |  [x]   |
| ⭐  |   9   |   §9    | The smart exit sorts nit-picking well enough to act                                                          | §5              |  [ ]   |
| ⭐  |  10   |   §10   | Spiral detector threshold: rebase, redesign and legacy stop handling -- 5 left when its review chain stopped | §5              |  [ ]   |
| ⭐  |  11   |   §11   | Review follow-up: Each judge use names its key and its providers -- 2 closing-pass P1s, fixed, to review     | §8              |  [ ]   |
| ⭐  |  12   |   §12   | The judge's uses replayed on Opus 5.6                                                                        | §2              |  [ ]   |
| ⭐  |  13   |   §13   | Review follow-ups converge: one open follow-up a file                                                        | --              |  [ ]   |
| ⭐  |  14   |   §14   | The time a review or a push takes is used                                                                    | --              |  [ ]   |
| ⭐  |  15   |   §15   | A section too big to finish is split before it starts                                                        | --              |  [ ]   |
| 💎  |  16   |   §16   | Gemini reviews what Astra's provider refuses                                                                 | --              |  [ ]   |
| 💎  |  17   |   §17   | A completion review compares with the strongest competitor                                                   | --              |  [ ]   |

Old TODO-08 numbers: §1 was §63, §2 was §76, §3 was §78, §4 was §80, §5 was §81, §6 was §84, §7 was §86, §8 was §95.

## 1. A repeated finding dispatches a redesign pass

**Release:** later

> **Spawned-by:** root
> **User impact:** 76% of consecutive round pairs re-flag the same file; patching case by case keeps the chain going.

Delivered by [§2](#2-smart-mechanics-dispatcher-gates-and-the-judge-uses) (operator, 2026-11-28): the trigger is a repeated finding class in lines the previous fix added, which the judge matches, not three hits on one function.

- [x] A blocking finding whose class repeats in lines the previous fix commit added refuses the next `round` until a `plan` pass reviews a written replacement design (the redesign pass): `review_gates.spiral`, shipped in §2
- [x] Commit: `"review: a repeated finding dispatches a redesign pass"` (landed as §2's commit)

**Test checkpoint:** a repeated class in last-fix lines refuses the next round with the class, its occurrences and its lines; a repeat in older lines, or a new class, does not.

## 2. Smart mechanics: dispatcher gates and the judge uses

> **Spawned-by:** root (operator, 2026-11-28: asked for directly, so it is started while infrastructure takes more than a third of review passes)
> **User impact:** a writer can run parallel passes on one candidate, ship code on a design nobody reviewed clean, and patch one finding class round after round; parks with answers and duplicate sections go unnoticed, and a looping session is told only that it is idle.

**Needs:** operator

Part 2 of the operator's handover `2026-11-28-smart-mechanics.md`. The Conclave judge (`global/mechanics/judge.py`, Opus 5.5 medium) is called by path; it advises and a script decides. It never reviews, writes no receipt and counts toward no cap. Every use runs report-only until its replay passes and is recorded in `.conclave/mechanics.json`; any judge failure keeps today's behaviour. XREF: [§1](#1-a-repeated-finding-dispatches-a-redesign-pass) (the spiral detector is its delivery).

- [x] `scripts/mechanics.py`: judge path from `.conclave/local.toml` `[mechanics] judge`; `ask`, `may_act`, `report_only`, `record_replay`; excerpts only, never a whole file
- [x] One pass per candidate: the dispatcher (both routes) refuses a pass while another of the section runs, and a creditable same-kind pass on an identical candidate (head, index, worktree) unless the prompt carries `rejected:`
  - Acts since 2026-11-29: the operator chose serial waves (todo/answers.md Q68 A) and the replay is recorded.
- [x] Waves run serially: `three-pass-review.md` and `review-todo-section` dispatch round, performance, completion one after another in one background call
- [x] `.conclave/lanes.toml` `[routing] claude` paths: `lane_bus._validate_paths` refuses them to every worker grant, claim and lease expansion
- [x] Plan receipts record `design_sha256` (the dispatcher hashes the hooked design and points the reviewer at its snapshot; the broker forwards `CONCLAVE_DESIGN_SHA256`) and `redesign_of`; such plans inherit the section base
- [x] Use 5: a round, and the stamp, are refused while the section's newest hooked design has no clean plan pass
- [x] Use 1 (spiral detector, delivers §1): a repeated class in last-fix lines refuses the next round until a clean `Redesign of:` plan pass
  - Stateless since `ac734a555`; its review continues in [§3](#3-the-stateless-spiral-detector-and-section-2s-missing-passes).
- [x] From the section's cap minus 3 spent passes the new refusals step aside (the cap rules own the endgame); the stamp then takes a `Spawned-by` follow-up naming the open design
- [x] Use 2 (review scope): the first prompt of each pass gets a threat model and a rejected-classes list
- [x] Use 3: `todo-staged-check.py` warns on a likely duplicate new section; the park matcher proposes the answer-naming stamp edit for the session to apply
- [x] Use 4a: the heartbeat nudges a busy session the judge says is repeating, naming the loop; evidence carries no argument or path text
- [/] Use 4b: worker diff pre-read for the Orchestrator. Moved to [§4](#4-smart-mechanics-use-4b-the-judge-pre-reads-each-worker-diff-before-it-is-integrated) (operator, 2026-11-29, Q72)
  - The switch itself (`[lane.main] engine`, `scripts/lane.sh` main start and stop, the single-lane lines in CLAUDE.md and `parallel-lanes.md`) is the operator's to start; the pre-read lands with it.
- [x] `notify.env` moves to `~/.conclave/secrets/overnight-notify.env`; `run-common.sh` reads the old path for one release
- [x] `.gitignore` ignores `.env` and `*.env` except `*.env.tpl`
- [x] Commit: `"mechanics: dispatcher gates and the judge uses"`

**Test checkpoint:** each replay passes on real history; with a fake judge every use falls back on a failed, refused or invalid answer; no request carries a whole file.

> **Test runner:** `python3 -m pytest scripts/overnight/tests/test_mechanics.py scripts/overnight/tests/test_review_gates.py scripts/overnight/tests/test_mechanics_uses.py scripts/overnight/tests/test_answered_parks.py scripts/overnight/tests/test_review_pin.py` | replays: `python3 scripts/overnight/replay/mechanics/replay.py <use>` (evidence in `scripts/overnight/replay/mechanics/<use>.json`)
> **Notes:**
> - What shipped: `scripts/mechanics.py` (the judge caller), `scripts/review_gates.py` (one-pass, design-gate, spiral-detector, review-scope), `loop_detect.py`, `todo_judge.py`, `[routing] claude` in `lanes.toml`, and six replays recorded in `.conclave/mechanics.json` (the spiral detector is report-only, §3).
> - How it integrates: `codex-dispatch.sh` takes a per-section lock, runs the gates on the pinned candidate and records `dirty_paths`, `design_sha256`, `redesign_of` and `inherit_base`; the commit gate applies the design predicate at the stamp; the staged check, `stale_parks.py --match-answers` and the heartbeat call their uses; the judge gets an allowlisted environment.
> - Downstream effects: a redesign plan never moves a section's start (`review_pin.plan_start`); receipts from before the checkout move find their transcripts again (`review_pin.resolve_log`); `A: (run decided` answers now count as answered.
> - Canonical doc: [Smart Mechanics](../../docs/infrastructure/smart-mechanics.md); decisions in todo/answers.md Q67 to Q70.
> - Scope boundary: use 4b waits for the Claude Orchestrator switch; one-pass acts since Q68 was answered (A).
> **Verified:** 2026-11-29 | commit `ac734a555` | 14/15 items (use 4b parked on the Claude Orchestrator switch) | build OK | mechanics suites 91 passed | six replays recorded in `.conclave/mechanics.json`; the spiral detector is report-only (its replay fails, §3)
> **Quality reviewed:** 2026-11-29 | Codex: plan 10, round 3, redesign plan 17 (30 passes, past the 20 + 3 cap of convergent review, TODO-08 §77) | every finding through the last redesign review was fixed with a regression; the spiral detector's stored-state design drew 18 redesign passes and was replaced by a stateless one | open, filed in [§3](#3-the-stateless-spiral-detector-and-section-2s-missing-passes): the stateless detector's own review, and the performance and completion passes §2 never reached

## 3. The stateless spiral detector and section 2's missing passes

> **Spawned-by:** section 2 (review)
> **User impact:** the spiral detector now refuses review rounds in every section, yet its stateless design has had no review of its own, and §2's gates and judge uses never had the performance or completion pass; a defect there stalls or misleads every section's review chain.

§2 reached the review cap before its spiral redesign was reviewed and before its performance and completion passes (operator, 2026-11-29: stamp it exhausted and review the follow-up afresh, convergently). Every pass names `REVIEW_BASE=01a905d56` (the commit before §2's code, so no pass sees only §3's edits) and runs from a clean worktree at the commit under review, so no unrelated uncommitted change enters the candidate. §2's open spiral trigger needs no clearing: it refuses only §2 rounds, and §2, past its ceiling, gets no further pass; the stateless design it asked for is reviewed here. XREF: [§2](#2-smart-mechanics-dispatcher-gates-and-the-judge-uses), [§1](#1-a-repeated-finding-dispatches-a-redesign-pass).

- [x] The stateless spiral detector (`review_gates.spiral`, `evaluate_receipt`, `newest_wave`, `cleared`): plan and round passed, round clean at round 9 (`bd34a9fb3`)
- [x] §2's code got the round pass on commits: 9 rounds from `01a905d56`, clean at `bd34a9fb3`
- [x] §2's dispatcher gates, judge caller and uses got 11 performance passes, every finding fixed with a regression
- [x] The completion pass and a clean final performance pass moved to [§6](#6-spiral-detector-closing-review-passes) as open items (the cap closed §3)
- [x] The spiral detector is report-only (no record in `.conclave/mechanics.json`) until its threshold work in [§5](#5-the-spiral-detectors-threshold) passes its replay
- [x] Every decision a use reaches is logged with `acted` (`mechanics.decide`), and `mechanics.py --status` says per use whether it acts and what it did
- [x] Landed as the series ending `035573c46` (one commit per review pass's fixes)

**Test checkpoint:** `test_review_gates.py`, `test_mechanics.py` and `test_mechanics_uses.py` pass; the round, performance and completion passes on the committed candidate end below blocking under convergent review. The spiral replay is §5's checkpoint, not this section's.

> **Notes:**
> - What shipped: the review fixes to §2's mechanics (bounded judge output and shared deadlines, a judge runner that records signals instead of raising them, the heartbeat's monotonic tick and server-side tmux send guard, one manifest read per dispatch, batched spiral attribution), the pre-commit record's per-PID start identity and atomic publication, the duplicate check on the index snapshot, and `review_gates.py check --spent/--cap`.
> - How it integrates: the gates and uses keep their callers; `codex-dispatch.sh` wires `--spent/--cap` in [TODO-08 §83](TODO-08-automation-hardening.md#83-a-later-commit-stales-only-the-passes-whose-files-it-changes); the lane lifecycle's interrupt test moved to its own file so neither stays over the runner's 600 s per-file limit.
> - Scope boundary: the round, performance and completion passes on the final candidate are [§6](#6-spiral-detector-closing-review-passes); the spiral threshold is [§5](#5-the-spiral-detectors-threshold).
> **Verified:** 2026-11-30 | commit `035573c46` | 7/7 items (the completion pass and a clean final performance pass moved to §6) | mechanics, review-gate, heartbeat and hook suites pass; the runner suite passed at every commit | one-pass, design-gate, review-scope, duplicate-section and loop-detect replays re-recorded and pass
> **Quality reviewed:** 2026-11-30 | Codex: plan 3, round 9, performance 11 (23 passes: pass_cap 20 plus closing_cap 3) | round clean at round 9; every performance finding was fixed with a regression; the judge runner's raising signal handlers drew four passes and were replaced by handlers that only record | open, filed in [§6](#6-spiral-detector-closing-review-passes): the round, performance and completion passes on the final candidate

## 4. Smart mechanics use 4b: the judge pre-reads each worker diff before it is integrated

> **Spawned-by:** section 2 (review) (use 4b of the 2026-11-28 smart-mechanics handover, parked on the Orchestrator switch; operator, 2026-11-29)
> **User impact:** a worker's handoff reaches `main` on its own say-so; a diff outside its lease, a weakened test, or a repeat of a fixed finding class merges before anyone looks.

The judge (`scripts/mechanics.py`, [§2](#2-smart-mechanics-dispatcher-gates-and-the-judge-uses)) advises and a script decides; it never reviews and writes no receipt. While the scripted integrator is live the pre-read runs in its pick step ([TODO-11 §20](TODO-11-lanes-and-integration.md#20-the-scripted-integrator-lands-ready-handoffs-in-batches)), on Sonnet 5.5 at medium effort (operator, 2026-12-02). The pre-read runs in [TODO-11 §16](TODO-11-lanes-and-integration.md#16-the-claude-orchestrator-switch-the-runner-on-main-three-agy-worker-lanes)'s merge step and is report-only until its replay passes.

- [/] The merge step asks the judge one narrow question over a diff excerpt (never a whole file): outside the lease, a weakened test, or a fixed class repeated
- [/] A `hold` keeps the handoff `ready` with the reason on `lane_bus`; a judge failure integrates as today; every decision is logged with `acted`
- [/] Replay on TODO-11 §14's and TODO-11 §15's recorded handoffs (`replay/mechanics/worker-preread.json`), recorded in `.conclave/mechanics.json` only on a pass
  - Registered in `replay.py` as the `pre-read` replay and run once per pair of its route with `--provider`, so each provider acts only on its own pass ([§8](#8-each-judge-use-names-its-key-and-its-providers))
- [/] `docs/infrastructure/smart-mechanics.md` gains the use 4b row

**Test checkpoint:** with a fake judge a hold keeps the handoff ready, a failure integrates, and no request carries a whole file.

> **Deferred:** Removed by the three-lane system (operator 2026-12-14, Q153): the scripted integrator is gone and main lands every handoff by hand; revivable from git history -> XREF: 00-infrastructure/TODO-11-lanes-and-integration.md §61 (item: "The lane code goes: `lanes.py`, `lane_bus.py`, `lane.sh`, `lane-desktop.sh`, `lane_registry.py`, `lane5/`, `mechanics/`, the lane map and registry, their hooks, tests, prompts and docs")

## 5. The spiral detector's threshold

> **Spawned-by:** section 3 (review)
> **User impact:** the spiral detector is report-only because one repeated class in last-fix lines fired in 3 of 5 healthy converging chains; until its threshold is right, a writer that patches one class round after round is told nothing.

Measured 2026-11-29 on receipts that read commits: TODO-06 sections 29 and 41 and TODO-17 section 1 fired, system logging TODO-08 section 18 and TODO-17 section 21 did not, and two waves were left undecided. XREF: [§3](#3-the-stateless-spiral-detector-and-section-2s-missing-passes), [§1](#1-a-repeated-finding-dispatches-a-redesign-pass).

- [x] The detector refuses only when one class repeats across two consecutive fixes (section 1's original "third consecutive" shape), or a threshold the replay shows better
- [x] A plateau stops the rounds early: three rounds without a fall in blocking findings refuse the next round
  - Operator, 2026-12-04: TODO-11 section 19 fell from 13 P2 to 2 by round 6, then held at 2 to 4 a round through round 18 while the detector was report-only; a redesign at round 9 or later comes too late to save the passes.
  - The replay includes TODO-11 section 19's chain as one that must stop by its ninth round.
- [x] How a chain stops is part of the rule: a stop admits only a redesign that removes the repeating class, or a filed follow-up
  - Operator, 2026-12-04: stopping is not enough; the way out has to end the class, not pause it.
  - A `Redesign of:` plan pass must name the mechanism it replaces, the class of findings that mechanism kept producing, and a regression test for the class (the global rule for a gap reopened twice), and the reviewer judges that claim.
  - After the redesign lands, a repeat of the same class refuses again and files the rest as a Spawned-by follow-up instead of allowing a second redesign of the same mechanism.
- [x] A stopped chain is judged before it is filed: residual nit-picking ends the rounds and the section is stamped with nothing filed
  - Operator, 2026-12-04: the detector is smart; when the remaining findings are nit-picking (wording, style, contrived edge cases with no real defect), the rounds end, the section is stamped and the chain moves on without a follow-up.
  - The judge classifies each remaining finding as a real defect in a mechanism (a redesign), real but outside the section (a Spawned-by follow-up) or nit-picking (dropped), and the receipt records each verdict and its reason so the call can be audited.
  - The replay includes chains whose last rounds were nit-picking, which must stop and stamp, and chains whose last findings were real, which must not.
  - Built and recording each verdict; dropping nit-picking acts only once its own replay passes (Q107, section 9): on 2026-12-04 the judge ended neither Q39 wave.
- [x] The two undecided waves are resolved (decided, or shown unattributable)
- [x] The spiral replay passes on attributable chains and is recorded in `.conclave/mechanics.json`
- [x] The replay includes the five spirals the watcher steered by hand on 2026-12-02 and 2026-12-03 as chains that must fire, each before its steer
  - TODO-07 §4 (lane-2): rounds at `0e4475bcf` to `4c0243e8c`, each P1 in the detach, fork-mirror and swap-rollback code the previous fix added
  - TODO-03 §25: the MAT rule (rounds 15 to 17) and the boot clock (rounds 25 to 28: timestamp, watchdog, CMOS, RTC driver)
  - TODO-33 §18 and TODO-01 §23: IXFS truncate, shrink and snapshot findings in `ixfs_ops.c` on 2026-12-03, `2b6f0bcea` to `ca4481591`
  - TODO-01 §23: the grown memory map, rounds 39 to 42 (`a3c32b08e` to `321aeeef4`), every P1 in its placement logic
  - Record: `.claude/overnight/watcher/steering-classes.md`
- [x] An existing mandatory replay hit has only one fix to inspect
  - P2, plan pass at `6e8bfea00` on this section as TODO-08 section 81
  - Recommendation: Change that receipt's expected outcome to an observed single repeat that admits the next round. Check the remaining legacy positive expectations against the new threshold before retaining them as activation criteria.
- [x] A successful redesign leaves its stop active at stamp time
  - P2, plan pass at `6e8bfea00` on this section as TODO-08 section 81
  - Recommendation: Have dispatch and stamp resolve the same active stop. A cleared redesign should supersede its matching first stop and restore normal round requirements. Exercise the sequence through a clean stamp with no follow-up.
- [x] A pre-redesign match cannot establish whether the redesigned class survived
  - P2, plan pass at `6e8bfea00` on this section as TODO-08 section 81
  - Recommendation: Bind the cleared plan to its triggering finding class. Check recurrence against that class independently of the adjacent-wave evidence, and specify the permitted exit when an unrelated class triggers after a redesign.
- [x] The judge can select an older match and hide a qualifying consecutive repeat
  - P2, plan pass at `6e8bfea00` on this section as TODO-08 section 81
  - Recommendation: For the consecutive-fix decision, first select findings from the preceding ancestral wave whose cited lines belong to its fix. Give the judge that eligible set, so every returned match satisfies the attribution rule.
- [x] A pre-steer hit can credit the wrong watcher incident
  - P2, plan pass at `6e8bfea00` on this section as TODO-08 section 81
  - Recommendation: Give each incident an eligible receipt or head window with both a start and a steer cutoff. Require a distinct trigger in each window and record the triggering receipt and reason.
- [x] Commit: `"mechanics: the spiral detector's threshold"`

**Test checkpoint:** `python3 scripts/overnight/replay/mechanics/replay.py spiral-detector` passes with every attributable wave decided.

> **Test runner:** `python3 -m pytest scripts/overnight/tests/test_review_gates.py scripts/overnight/tests/test_review_spawn.py scripts/overnight/tests/test_three_pass_gate.py scripts/overnight/tests/test_review_gate.py scripts/overnight/tests/test_mechanics_uses.py` (308 pass) | replay: `python3 scripts/overnight/replay/mechanics/replay.py spiral-detector` (evidence in `scripts/overnight/replay/mechanics/spiral-detector.json`)

> **Notes:**
> - What shipped: the stop gate in `scripts/review_gates.py` (a plateau of three rounds, two consecutive fixes landing one class, the redesigned class matched wherever it survives, the newest candidate per head), the stop ledger in `review_pin.py` the stamp reads, the three-way sort of a stop's findings and the filer in `review_spawn.py`, and the replay with its held-out set, which now applies the live cap and endgame before crediting the detector.
> - How it integrates: `codex-dispatch.sh` runs the gate under the section lock with one 90-second budget; in the endgame it enforces a recorded stop and judges nothing new; the stop's filing runs in what is left of that budget.
> - Scope boundary (watcher steer, Q108): interactions with filing, continuation files and the stamp, and worker handoff of a stopped round, are [§10](#10-spiral-detector-threshold-rebase-redesign-and-legacy-stop-handling).

> **Verified:** 2026-12-04 | commit `c1b75a7b2` | 34/34 items | mechanics, review-gate, review-spawn and three-pass gate suites 308 passed | the spiral-detector replay passes and is recorded in `.conclave/mechanics.json`: the held-out set (the five watcher-steered spirals, old section 92 by round 9) and section 74's agy spiral (13:09) are stopped by the detector, Claude's section-74 spiral by the pass cap at 16:08 (it ran in the endgame), recorded as the cap's
> **Quality reviewed:** 2026-12-04 | Codex: plan 8, round 4, performance 7, completion 1, reconciliation 2 (22 passes: pass_cap 20 plus 2 closing) | the round chain was stopped by this section's own detector and took the follow-up exit; the last performance and reconciliation passes on `c1b75a7b2` are clean; every other finding was fixed with a regression, except two rejected under Q39 and Q108 (a FIFO in place of the stop ledger; an 18 ms replay scan difference) | open, filed in [§10](#10-spiral-detector-threshold-rebase-redesign-and-legacy-stop-handling): 5 items (stamp re-reads, plateau rescans, double plan sync, worker handoff of a stopped round, recurrence identity of a ticked finding)

- [x] A clean round makes every later blocking count look like a plateau
  - P2, plan pass at `ebd7e7b6a`, `todo/00-infrastructure/TODO-12-smart-mechanics.md:132-134`
  - Recommendation: Start a new plateau-counting interval when blocking findings reappear after a clean round. Require 0, 8, 5, 2 to continue and retain the round-nine stop for TODO-11 section 19.
- [x] An adjacent-wave match can conceal recurrence of a redesigned class
  - P2, plan pass at `ebd7e7b6a`, `todo/00-infrastructure/TODO-12-smart-mechanics.md:137-138`
  - Recommendation: Determine redesigned-class recurrence independently across the whole newest wave and give it precedence over ordinary repeat matches. Cover a finding that matches both entries.
- [x] Clearing a redesign can discard an outside finding from the same stop
  - P2, plan pass at `ebd7e7b6a`, `todo/00-infrastructure/TODO-12-smart-mechanics.md:135-141`
  - Recommendation: Track disposition per finding. A cleared redesign should discharge only the findings its class covers. Require a filed item for each outside finding before releasing its obligation, including when redesign and filing occur on different attempts.
- [x] An older follow-up can satisfy a new stop without containing its findings
  - P2, plan pass at `ebd7e7b6a`, `todo/00-infrastructure/TODO-12-smart-mechanics.md:135-138`
  - Recommendation: Bind each required follow-up item to its stop and source finding. At stamp time verify coverage in the staged TODO. Exercise a failed filing with an older open follow-up already present.
- [x] The replay uses the judge's own classification as its expected result
  - P2, plan pass at `ebd7e7b6a`, `todo/00-infrastructure/TODO-12-smart-mechanics.md:139-145`
  - Recommendation: Pin independently reviewed expected dispositions to specific receipt and finding IDs before running the replay. Include an all-nit wave and a mixed wave with a real finding, and verify the resulting filing and stamp decisions against those expectations.

- [x] A recorded stop holds in the endgame too (`test_a_recorded_stop_holds_in_the_endgame`)
- [x] The recorded stop alone is a stopped chain's round evidence (`test_a_failed_round_after_the_stop_does_not_hold_the_stamp`)
- [x] The legacy no-findings stop path is removed: every stop carries its findings (Q108)
- [x] A recorded stop refuses whatever the replay record now says (`test_a_recorded_stop_holds_in_the_endgame`)
- [x] A cleared redesign lifts only the round loop; its findings are filed in the section itself (`test_a_redesign_lifts_the_round_loop_but_every_finding_is_still_filed`)

- [x] The stamp takes each stop finding filed in the section or its follow-up (`test_a_mixed_stop_filed_at_the_stop_then_redesigned_files_each_finding_once`)
- [x] Only a checked, recorded redesign names its trigger on the receipt (`test_only_a_checked_redesign_names_its_trigger_on_the_receipt`)
- [x] A recorded stop exempts the round from the unreadable-manifest check (`test_a_stopped_round_hidden_by_an_unreadable_line_is_not_owed`)

- [x] A redesign names its trigger only once its class is saved (`test_a_redesign_whose_class_was_not_saved_does_not_name_its_trigger`)
- [x] Stop filing counts ticked items as filed, like the stamp (`test_a_retried_stop_filing_never_reopens_a_ticked_finding`)

- [x] Stop filing reads the continuation file's items too (`test_a_redesign_never_reopens_a_finding_filed_in_the_continuation`)

- [x] The stamp reads both provenance spellings the filer does (`test_a_follow_up_spelled_with_the_section_sign_counts`)

- [x] [record] The replay applies the live cap and endgame: a cap exit is recorded as the cap's, never the detector's
- [x] [plan-delivery] The redesigned class is matched in every blocking finding, fix-added line or not
- [x] [plan-delivery] Only the newest candidate on a head is compared; a superseded review never stops a chain

- [x] [fix-range] The redesigned class is matched on a rewritten head with no reviewed ancestor

## 6. Spiral detector: closing review passes

> **Spawned-by:** section 3 (review)
> **User impact:** the judge runner, the review gates' budgets and the heartbeat's tick changed after section 3's last clean round; until they get a round, a clean performance pass and the completion pass, a defect there can stall a review dispatch or leave a judge running past the run's heartbeat.

[§3](#3-the-stateless-spiral-detector-and-section-2s-missing-passes) closed at 23 passes (pass_cap 20 plus closing_cap 3): its round was clean at round 9 (`bd34a9fb3`), and the eleven performance passes after it each found narrow edge cases that were fixed with a regression, the last ones in the closing commit. These passes review that final candidate convergently: the round's fix range starts at `bd34a9fb3`. What they cover: bounded judge output and the shared deadlines (`mechanics._run_judge`, `GATE_BUDGET_SECS`, `DUPLICATE_BUDGET_SECS`, `loop_detect.JUDGE_SECS`), the judge runner recording signals instead of raising them, the heartbeat's monotonic tick and tmux send guard, and `review_gates.py check --spent/--cap`. XREF: [TODO-08 §83](TODO-08-automation-hardening.md#83-a-later-commit-stales-only-the-passes-whose-files-it-changes) wires `--spent/--cap` in the dispatcher.

- [x] The round pass on the final candidate: 13 rounds from `bd34a9fb3`, every finding fixed with a regression; the round on the last fixes moved to [§7](#7-spiral-detector-heartbeat-round-and-plan-passes-still-owed) (the cap closed §6)
- [x] The performance pass on the final candidate: 8 passes, every finding fixed; the last read the final candidate (the 23rd pass, closing the section at its cap)
- [x] The completion pass against §3's checklist, then a reconciliation: both findings fixed (a tmux client that ignores TERM, a query in the tick's last second); a session rename within one send rejected as outside the threat model

**Test checkpoint:** `test_mechanics.py`, `test_mechanics_uses.py`, `test_review_gates.py` and `test_one_session_run.py` pass; the round, performance and completion passes end below blocking under convergent review.

> **Notes:**
> - What shipped: the review fixes to §3's final candidate: the heartbeat's delivery-time ownership check redesigned (stop handlers armed first and only recording, one exit path that kills the check's child then its session and re-delivers a recorded stop, an in-session watchdog that also removes its directory, a cap that `HEARTBEAT_OWNER_CHECK_SECS` can only shorten), `tmuxq` hard-killing a client that ignores TERM and fitting each query in the fraction of the tick that is left, and the launch-evidence teardown test's start-up slack.
> - Scope boundary: the round on the commits after the last round (`3c341dd48` onward) is [§7](#7-spiral-detector-heartbeat-round-and-plan-passes-still-owed).
> **Verified:** 2026-11-30 | commit `59633fb3f` | 3/3 items | `test_one_session_run.py` 73 pass in both modes; mechanics, review-gate and hook suites pass; the runner suite passed at every commit
> **Quality reviewed:** 2026-11-30 | Codex: round 13, performance 8, completion 1, reconciliation 1 (23 passes: pass_cap 20 plus closing_cap 3) | every finding fixed with a regression except a tmux session renamed within one send (rejected: outside the threat model); the ownership check's signal handling drew five rounds and was redesigned to one recorded-stop exit path | open, filed in [§7](#7-spiral-detector-heartbeat-round-and-plan-passes-still-owed): the round on the last fixes, the plan pass §6 never had, and the performance pass its last one owed (it read uncommitted changes)

## 7. Spiral detector: heartbeat round and plan passes still owed

**Release:** later

**Needs:** attended

> **Spawned-by:** section 6 (review)
> **User impact:** the heartbeat's ownership check and its tmux queries changed after section 6's last round; until a round reads them, a defect there can hold a heartbeat tick or leave the check running after a stop.

[§6](#6-spiral-detector-closing-review-passes) closed at its cap (20 passes plus 3 closing). Its last round's findings and the closing passes' findings were fixed after that round, in the commits from `3c341dd48` to `59633fb3f`: the ownership check killing its child before its session, the cap setting `HEARTBEAT_OWNER_CHECK_SECS`, and `tmuxq`'s hard kill and last-second bound. This section is that round, reviewed convergently with the fix range starting at the last round's candidate, and the plan pass §6 never had.

- [/] The round pass on today's `scripts/overnight/heartbeat.sh` (`owner_ok`, `owner_end`, `tmuxq`) and `scripts/overnight/tests/test_one_session_run.py`, fix range `670eac47f..HEAD` on those two files
  - Round 2 at `efdbd759d`: two test findings fixed here; four findings in the frozen `heartbeat.sh` wait for an attended session (items below), then the round runs again on the fix.
- [x] The plan pass owed by §6, on §6's whole plan and checklist (the judge runner, gate budgets, signal handling, `review_gates.py check --spent/--cap`, the heartbeat)
- [/] The performance pass owed by §6, on today's two files (its last one read a tree with uncommitted changes)
  - Waits on the frozen-file fixes below, so it reads the heartbeat that ships.

**Test checkpoint:** `test_one_session_run.py` passes in both modes; the round ends below blocking under convergent review.

- [x] The round and performance passes can review a different candidate
  - P2, plan pass at `0c09fb8b1`, `todo/00-infrastructure/TODO-12-smart-mechanics.md:246-250`
  - Recommendation: Specify a clean checkout at `59633fb3f` for the owed performance pass and use `670eac47f..59633fb3f` for the round. Verify the candidate recorded on each receipt before checking the item. If review produces a fix, identify the successor commit explicitly.
  - Decided: the passes read today's two files (about 1,235 lines changed since `59633fb3f`), the code that ships; a review of the historical checkout would clear debt on code that no longer exists. The round's fix range is `670eac47f..HEAD` on those files; each receipt's candidate is checked before its item is ticked.
- [x] The plan pass can close without assessing section 6's plan
  - P2, plan pass at `0c09fb8b1`, `todo/00-infrastructure/TODO-12-smart-mechanics.md:248-249`
  - Recommendation: Make section 6's plan and checklist the explicit subject of the owed plan pass. Keep the historical heartbeat fix range for the round, and credit the plan item only when its review addresses section 6's full scope.
  - Fixed: the plan item now names §6's whole plan and checklist, and the plan pass is dispatched on it.

- [/] A stalled liveness probe can stop heartbeat recovery indefinitely (attended: `heartbeat.sh` is frozen)
  - P1, plan pass at `efdbd759d`, `scripts/overnight/heartbeat.sh:346`
  - Recommendation: Extend the section 7 round to cover the first liveness and ownership probes. Bound both by the tick, preserve the distinction between a confirmed absent session and an unanswered probe, and test a stall on the first lookup. Verify that the tick returns without relaunching a live writer.
- [/] The delivery child skips the verifier's session-state decision (attended: `heartbeat.sh` is frozen)
  - P2, plan pass at `efdbd759d`, `scripts/overnight/heartbeat.sh:215-226`
  - Recommendation: Make `run_session_state` available in the bounded child and make the verifier refuse unexpected statuses. Add a delivery regression where the initial liveness check succeeds, the delivery-time session probe is indeterminate, and subsequent marker reads would succeed. Assert that nothing is pasted.
- [/] Temporary-directory I/O can hold the tick before either deadline exists (attended: `heartbeat.sh` is frozen)
  - P1, round 2 at `efdbd759d`, `scripts/overnight/heartbeat.sh:209-217`: `mktemp` and the watchdog's `rm` run before the deadline and the kill.
- [/] A failed timeout-marker write turns an inconclusive lookup into approval (attended: `heartbeat.sh` is frozen)
  - P2, round 2, `scripts/overnight/heartbeat.sh:219-225`: the verifier must return inconclusive itself, not through a file.
- [/] Under job control the checked PID is the `setsid` launcher, not the verifier (attended: `heartbeat.sh` is frozen)
  - P2, round 2, `scripts/overnight/heartbeat.sh:215-229`: disable monitor mode for the launch or hand back the real session id.
- [/] A one-second ownership cap can expire almost at once (attended: `heartbeat.sh` is frozen)
  - P2, round 2, `scripts/overnight/heartbeat.sh:228-234`: one fractional deadline, the earlier of tick and start plus cap.
- [x] Test teardown missed the detached ownership session
  - P2, round 2, `test_one_session_run.py:1544-1559`. Fixed: `_reap` also ends every process carrying the run's tag, which the `setsid` session inherits.
- [x] The last-second hard-kill test could pass without launching tmux
  - P3, round 2, `test_one_session_run.py:1889-1901`. Fixed: the fake client records its PID; the test requires it and that it ended.

## 8. Each judge use names its key and its providers

> **Spawned-by:** root (operator, 2026-12-02)
> **User impact:** the integrator's judge calls would spend the shared mechanics key and Anthropic only, while a key of its own and the OpenAI and Google credits sit unused, and nothing bounds the judge's spend in a day.

The judge stays in Conclave-SDK, shared by every repository (operator, 2026-12-02, reversing the same day's decision to move it here). The judge-side work (a daily cap of $8 over all uses, a key chosen per request, and routing each use to its own provider and model with fallback across Anthropic, OpenAI and Google) is asked of Conclave-SDK over Heliograph; this section is this repository's side.

- [x] A mechanics request names its key (`mechanics` by default, `integrator` for the integrator's two uses) and the use's provider order, each provider with its model
  - `mechanics.ROUTES` holds the integrator routes; a use with no route asks in the judge's default shape, the one its replay ran in
  - The integrator key is installed (`~/.conclave/secrets/anthropic-integrator.env`, its own Console workspace at $120 a month).
- [x] Each use's provider order is set from its replay: a provider acts for a use only once that use's replay passes on it
  - `replay.py <use> --record --provider P/M` settles one pair under `pairs`; once any pair is approved `ask()` sends only approved pairs (report-only, the whole route), `decide(answer=)` rechecks the served pair
  - Starting orders: the pre-read prefers Google, then OpenAI, then Sonnet 5.5; the culprit prefers Opus 5.5, then OpenAI. Effort medium wherever a provider has one.
  - The integrator uses' own replays, which approve their first pairs, are built with them: `pre-read` in [§4](#4-smart-mechanics-use-4b-the-judge-pre-reads-each-worker-diff-before-it-is-integrated), `culprit` in [TODO-11 §25](TODO-11-lanes-and-integration.md#25-the-integrator-names-a-red-batchs-culprit-and-starts-with-the-lanes); until then both only report
- [x] A judge answer that names the provider that served it is read as an answer, a call refused by the daily cap keeps the plain behaviour, and the decision log records the provider
  - One log line per call: served, capped, failed or unapproved, with the pair; `--status` counts them under `judge`
- [x] `docs/infrastructure/smart-mechanics.md` names the providers, the keys, the daily cap and the integrator's two uses
- [x] Commit: `"mechanics: each judge use names its key and its providers"`

**Test checkpoint:** with a fake judge, a request carries the use's key and provider order, a cap refusal keeps the plain behaviour, and a use without a passing replay on a provider never acts on that provider's answer.

**Notes:** Redesign of the judge tag framer (2026-12-09): rounds 3 to 5 each found a framing defect in the line reader the previous fix had added (excerpt order, CRLF, CR at EOF, `served bytes`), so `_TagLines` was replaced by one framer with stated rules (LF ends a line, a CR counts only before LF, the cap applies to the payload, a claim needs a token boundary) and a regression that feeds every case whole, at every split point and byte by byte. Second redesign (2026-12-09, performance passes 5 to 9): each pass found another writer or reader that could block on a non-regular file at one of the module's own paths, so the per-writer fixes were replaced by `_append_now` (one non-blocking append, whole record to a regular file, at most PIPE_BUF to anything else) and `_read_regular` (opens without blocking, reads only a regular file), with one regression that puts a FIFO at every path.

- [x] Carry the serving pair through to the action
  - P2, plan pass at `34c9137bc`, `scripts/mechanics.py:515-521`
  - Fixed: `ask()` returns an `Answer` with `served` and `shape`; it drops an approved-shape answer whose pair was withdrawn, and `acts_on()` rechecks at `decide()`; tested for an empty intersection and a mid-call withdrawal
- [x] Define the plain result for a provider-tagged success
  - P2, plan pass at `34c9137bc`, `todo/00-infrastructure/TODO-12-smart-mechanics.md:295-301`
  - Fixed: a tagged answer from an approved pair acts (API and cache tested); the item now says so, and only failures and cap refusals keep the plain behaviour
- [x] A legacy pass does not establish which model answered
  - P2, plan pass at `34c9137bc`, `scripts/overnight/replay/mechanics/replay.py:763-774`
  - Fixed: existing records keep their default-shape activation and gain no pair; a pinned replay passes only if its pair answered at least once and every answer came from it
- [x] Preserve evidence for each independently approved pair
  - P2, plan pass at `34c9137bc`, `scripts/overnight/replay/mechanics/replay.py:764-774`
  - Fixed: a pinned replay writes `<use>@<provider>-<model>.json` and settles only its pair; tested that one pair's evidence survives another's pass and failure
- [x] The missing-judge notification can exceed a caller's deadline
  - P2, plan pass at `34c9137bc`, `scripts/mechanics.py:354-359`
  - Fixed: the note gets what is left of the caller's budget and is neither sent nor stamped when none is left (in the machinery commit beside this section)

- [x] A deeply nested judge answer is a failed call, not a crash in the park scan
  - P1, completion pass at `6f552f68d`; `_read_answer` treats RecursionError as a broken answer; `test_a_deeply_nested_answer_is_a_failed_call_not_a_crash`
- [x] Section 11's user-impact line says section 8 fixed both framing defects in `67834846d`
  - P3, completion pass at `6f552f68d`

- [x] A later serving claim with any separator after `by` clears the earlier pair
  - P2, completion pass at `3c58f7e8e`; a claim ends at a non-word character (CLAIM_RE, PROTOCOL_LINE_RE, CAPPED_RE); tab, colon and CR cases in the framing matrix
- [x] A complete CRLF file is refused as a whole file
  - P2, completion pass at `3c58f7e8e`; `_read_text` reads with universal newlines and both sides are normalised; CRLF case in `test_a_whole_file_is_never_sent`
- [x] The provider-routing item says report-only requests go to the whole route
  - P3, completion pass at `3c58f7e8e`; item text corrected

- [x] A whole file is refused at every splitlines() boundary, not only CRLF
  - P2, reconciliation pass at `18460c95c`; `_whole_file` compares both sides split by `splitlines()` and joined with LF; form feed, VT, NEL and U+2028 in `test_a_whole_file_is_never_sent`

> **Test runner:** `python3 -m pytest scripts/overnight/tests/test_mechanics.py scripts/overnight/tests/test_mechanics_uses.py scripts/overnight/tests/test_review_gates.py scripts/overnight/tests/test_three_pass_gate.py scripts/overnight/tests/test_review_spawn.py` (383 pass)

> **Notes:**
> - What shipped: each judge use carries its own key and provider order to the judge (`scripts/mechanics.py`); approvals are per pair, `ask()` sends only approved pairs once one is approved, and `decide(answer=)` rechecks the pair that served; the judge's stderr is framed by one `_TagLines` with stated rules, and the whole call honours one absolute deadline.
> - How it integrates: replays settle pairs through `replay.py --record --provider`; the decision log names the serving pair on every call; no open in the module blocks on what sits at one of its paths (`_read_regular`, `_append_now`, `_replace_with`, `_record_lock`).
> - Scope boundary: a storage stall during a small regular-file append is outside the deadline, as `ask()` documents; the judge itself (key storage, routing, daily cap) lives in Conclave-SDK.

> **Verified:** 2026-12-09 | commit `b75fc346e` | 16/16 items | mechanics, mechanics-uses, review-gate, three-pass gate and review-spawn suites 383 passed at `b75fc346e`; every fix red-green checked against its parent commit
> **Quality reviewed:** 2026-12-09 | Codex: plan 1, round 7, performance 11, completion 2, reconciliation 2 (23 passes: pass_cap 20 plus closing_cap 3) | the round chain was stopped by the spiral detector and its two open findings filed in [§11](#11-review-follow-up-each-judge-use-names-its-key-and-its-providers), both fixed here in `67834846d`; the last reconciliation on `060b29ac6` approves; the closing performance pass on it found the stamp and lock files still opened blocking, fixed for every open in the module in `b75fc346e` and filed at the cap in §11 for its review; every other finding fixed with a regression, except two rejected and documented in `ask()` (a regular-file append stalled by writeback; dropping an answer received in budget whose validation ends late); a `ci-wait.py` finding the performance passes raised about another section's code went to TODO-11 §21 | open, filed in [§11](#11-review-follow-up-each-judge-use-names-its-key-and-its-providers): the two closing-pass P1s, fixed in `b75fc346e` and awaiting that section's review

## 9. The smart exit sorts nit-picking well enough to act

**Release:** later

> **Spawned-by:** section 5 (split)
> **User impact:** a stopped review chain whose last findings are nit-picking still files them as a follow-up section, because the judge's sort is not yet trusted to drop them.

Section 5 built the sort and its `smart-exit` use (`scripts/review_gates.py` `classify`, `_with_exit`), and logs an all-nit stop as `would_end`. Its replay (`python3 scripts/overnight/replay/mechanics/replay.py smart-exit`) failed on 2026-12-04: of the two TODO-08 section 34 waves the operator ruled contrived (todo/answers.md Q39), the judge ended neither, calling one finding of each a mechanism defect. It never called one of the five pinned real findings nit-picking. XREF: [§5](#5-the-spiral-detectors-threshold), Q107.

- [ ] The sort ends both Q39 waves and none of the pinned real ones, with no label changed except on a newly found record
  - Candidates: one judge question per finding; the reviewer's reproduction in the evidence; the section's recorded threat model as the first excerpt.
- [ ] The replay adds a held-out all-nit wave labelled from a record before the judge sees it, and passes on it
- [ ] The smart-exit replay is recorded in `.conclave/mechanics.json`
- [x] One never-narrow path list, `DEEP_PATHS`, sits beside `BOOT_PATHS` in `scripts/overnight/verify_tier.py`; the deep pass cap, `review_scope --deep`, the effort tier and the lineage allowance all read it
  - Product source paths only: kernel and boot as today, the graphics drivers and the compositor, user-mode storage and filesystem, security and crypto. `scripts/`, `.claude/` and other machinery never qualify.
- [x] `review_spawn --cap` walks a follow-up's Spawned-by (review) lineage and records each generation's blocking (P1 and P2) count
- [x] A generation whose blocking count does not shrink by about 20% against its parent gets at most two final follow-ups, then the last is stamped with nothing parked
  - A P1 always files, in any generation; the stop drops only P2, P3 and nits. A `DEEP_PATHS` lineage gets a longer allowance. Thresholds are recorded in `todo/answers.md`.
  - Live lineages on 2026-12-05: TODO-11 s20>s26>s29>s31 (28, 25, 5, 2), s27>s30>s32, s28>s33; TODO-12 s5>s10.
- [x] The smart-exit judge rates each follow-up finding's necessity: an all-nit set files no section, and a set mostly in lines the previous follow-up's fixes added calls a redesign of that mechanism instead
  - A judge failure keeps today's behaviour (the findings are filed).
- [x] A follow-up section's review covers its listed findings plus its fix range from its first round; anything new outside counts only as a P1 (`scripts/review_scope.py`)
- [x] Narrowing is judged: never on `DEEP_PATHS`; elsewhere the judge decides from what the fix range touches (risk, shared state, ABI), and a judge failure keeps the full scope
- [ ] `replay.py narrow-scope` replays labelled fix ranges (safe to narrow or not) and records its pass in `.conclave/mechanics.json`, so judged narrowing can act
- [ ] Commit: `"mechanics: the smart exit acts"`

> **Plan (2026-12-05, revised after the first plan pass):**
> - `DEEP_PATHS` and `is_deep()` in `verify_tier.py`; `review_pin.section_is_deep` and the effort tier named deep read it, so `--section-deep`, `review_scope --deep` and `section_cap` follow. Machinery never matches.
> - One lineage decision in `review_spawn.file_findings`, so the cap and the stop routes both pass through it; a stop and a cap filing into the same open child count as one generation. A generation's count is the P1 and P2 items of that follow-up (their `P1,` or `P2,` sub-bullet).
> - Declared P1s are kept first, on every route: the streak stop, an all-nit verdict and `review_gates._with_exit` / `review_pin.stop_required` never drop one, and filing and the stamp read the same retained set.
> - Owed passes are computed apart from findings: a stop that keeps no finding still files the owed-pass item, and a section stamps with no successor only when both are empty.
> - The lineage decision comes first and says whether a successor exists. A redesign call (most findings in lines the previous follow-up's fixes added) then goes to the current section only when the stop admits a plan and the pass budget remains; otherwise it rides on the successor as a `Redesign of:` plan item. A terminal generation (allowance spent, P2 and lower only, no owed pass) records its decision and stamps with no successor, redesign call included.
> - Follow-up scoping keeps the convergent rules: its first round and first performance pass review the follow-up's own changes exhaustively, completion is never scoped, later passes keep `fix_base`'s per-lens baselines, and the follow-up's listed findings are added to what each reviewer rechecks. Narrowing is never applied on `DEEP_PATHS` and elsewhere only on a judge yes.

- [x] A checked child item can satisfy a reopened cap finding
  - P2, round pass at `a5d2dc4cb`, `.claude/hooks/section_commit_gate.py:2556-2561`
  - Recommendation: Match the cap findings against the unchecked `items` already loaded. Add the checked-P1 plus unrelated-open-item case to the stamp regression.
  - Fixed at `0dc89a90f`: past the cap each open finding must be an open item of the follow-up.
- [x] The clean-candidate check rejects the dispatcher's actual index fingerprint
  - P2, round pass at `a5d2dc4cb`, `scripts/review_spawn.py:194-202`
  - Recommendation: Use the candidate producer's cleanliness contract and retain the originating candidate identity per finding, so a dirty receipt cannot disqualify a clean receipt at the same HEAD. Test with actual `launch()` fingerprints for both receipts.
  - Fixed at `0dc89a90f`: a clean candidate is a CLEAN_WORKTREE status digest, which covers the index.
- [x] Gap filing can restart a recorded terminal lineage
  - P2, round pass at `a5d2dc4cb`, `scripts/review_spawn.py:1010-1017`
  - Recommendation: Apply the recorded end whenever a filing targets a successor, including gaps redirected from a stamped parent. Extend the stamped-gap test with a terminal parent and verify that a P2 creates no child while a P1 still files.
  - Fixed at `0dc89a90f`: a recorded lineage end binds every filing past the section, gaps included.

**Test checkpoint:** `python3 scripts/overnight/replay/mechanics/replay.py smart-exit` passes, held-out wave included.

- [x] Enabling smart exit can discard a declared P1
  - P2, plan pass at `d987aa111`, `todo/00-infrastructure/TODO-12-smart-mechanics.md:318-321`
  - Recommendation: Preserve declared P1s before applying all-nit, majority-redesign or streak decisions. Make filing and stamp verification consume the same retained obligations. Exercise a P1 labelled nit both alone and alongside a P2 on the cap and spiral-stop routes.
  - Fixed: a P1 is kept on every route (cap sort, `_with_exit`, `stop_required`, an ended lineage); tests cover a P1 rated nit alone and beside a P2.
- [x] Below-cap spiral stops bypass the lineage limit
  - P2, plan pass at `d987aa111`, `todo/00-infrastructure/TODO-12-smart-mechanics.md:316-319`
  - Recommendation: Apply the lineage decision wherever a new review follow-up is filed, including --stop, and have the stop stamp check recognize that decision. Count one generation when stop and cap filing contribute to the same child.
  - Fixed: `file_findings` applies one lineage decision on the stop and cap routes, joining an open follow-up is not a generation, and the stop stamp check reads it (`_lineage_kept`).
- [x] The cap can request a redesign with no admissible pass
  - P2, plan pass at `d987aa111`, `todo/00-infrastructure/TODO-12-smart-mechanics.md:320-321`
  - Recommendation: Specify which section owns the redesign. Request it in the current section only while its trigger and budget admit it. Otherwise file the surviving findings and carry the redesign requirement into the successor's plan.
  - Fixed: the redesign item rides on the successor the cap files, first in its list; a root section or an ended lineage carries none.
- [x] An empty filing can erase an owed closing pass
  - P2, plan pass at `d987aa111`, `todo/00-infrastructure/TODO-12-smart-mechanics.md:317-321`
  - Recommendation: Compute owed passes independently of retained findings. Allow a no-successor stamp only when both sets are empty. Preserve an owed-pass item when the finding filter retains nothing.
  - Fixed: owed passes are judged apart (`_three_pass_issues` in the stamp gate); the stamp drops only the finding obligation, so an owed pass still needs its item.
- [x] A first-round baseline can hide a defect from the first performance pass
  - P2, plan pass at `d987aa111`, `todo/00-infrastructure/TODO-12-smart-mechanics.md:322-323`
  - Recommendation: Keep the first round and first performance pass exhaustive and completion unscoped. On eligible later passes, retain review_pin.fix_base's per-lens baseline, previous transcript and fallback rules. Add the follow-up's listed findings to the obligations the reviewer rechecks.
  - Fixed: first round and first performance stay exhaustive and completion unscoped; a follow-up only adds the recheck note (`review_scope --follow-up`).

- [x] A below-cap stop can forbid the redesign the plan requests
  - P2, plan pass at `bb529bd58`, `todo/00-infrastructure/TODO-12-smart-mechanics.md:331`
  - Recommendation: Route on the stop's admission decision as well as the remaining budget. When a below-cap stop admits only a follow-up, carry the redesign item into that follow-up.
  - Fixed: at a stop the redesign stays the stop's own exit; the cap's call goes into the follow-up it files, never as a pass on the stopped section.
- [x] A redesign at the terminal generation can restart the lineage
  - P2, plan pass at `bb529bd58`, `todo/00-infrastructure/TODO-12-smart-mechanics.md:328-331`
  - Recommendation: Make the lineage decision determine whether a successor exists before assigning the redesign. Attach the item when a successor is required. For a terminal P2-only wave with no owed pass, record the terminal decision and stamp without spawning.
  - Fixed: the lineage verdict runs on the redesign item too, so an ended lineage files no redesign and stamps with no successor.

- [x] [plan-delivery] A gap pass can create a third nonshrinking follow-up
  - P2, completion pass at `2ac7476be`, `scripts/review_spawn.py:1057-1068`
  - Recommendation: Apply the lineage decision whenever filing would create a review child, regardless of mode. Resolve the deep allowance for redirected gaps and test the stamped 10, 9, 9 case without a preexisting marker.
  - Fixed: every filing that creates a follow-up (a cap, a stop, or gaps of a stamped section) is a generation and takes the lineage verdict, with the deep allowance resolved for gaps too.
- [x] [plan-delivery] Joining a child in a continuation file can discard new P2s
  - P2, completion pass at `2ac7476be`, `scripts/review_spawn.py:1065-1078`
  - Recommendation: Resolve the open child across the parent and its continuations before deciding whether this filing adds a generation. Test a stop and a later cap contributing distinct findings to the same continuation child at the allowance limit.
  - Fixed: an open follow-up in a declared continuation counts as joined (`_continued_open`), so the filing adds no generation and the P2 reaches that child.
- [x] [plan-delivery, record] A dirty receipt disqualifies clean findings at the same HEAD
  - P2, completion pass at `2ac7476be`, `scripts/review_spawn.py:175-186`
  - Recommendation: Carry the originating receipt's candidate identity with each finding and use that receipt to decide blame eligibility. Add the same-HEAD, mixed-cleanliness case before retaining the checked record.
  - Fixed: each cap finding carries whether its own pass read exactly its head, so a dirty pass at the same commit no longer disqualifies a clean one.
- [x] [plan-delivery] The narrowing judge cannot see what a fix changed
  - P2, completion pass at `2ac7476be`, `scripts/review_gates.py:1177-1189`
  - Recommendation: Supply the changed hunks and relevant untracked content within the judge's evidence budget. Keep full scope when the changes cannot be shown. Test two same-stat edits with different contract effects.
  - Fixed: the judge is shown the changed lines of every layer and each new file's content; a new file that cannot be read keeps the full scope.
- [x] [record] Q115 describes the wrong cross-file lineage behavior
  - P3, completion pass at `2ac7476be`, `todo/answers.md:967`
  - Recommendation: Correct the implementation note to say the walk follows a readable sibling and stops when the parent cannot be resolved. Keep the decided thresholds.
  - Fixed: Q115 now says the walk follows a parent into a sibling TODO and stops only where it cannot be resolved or read.

- [x] Narrowing can send an untracked symlink’s target to the judge
  - P1, reconciliation pass at `65b78aa0f`, `scripts/review_gates.py:1183-1187`
  - Recommendation: Read entries through the no-follow traversal used by review_candidate. Keep full scope for links and special files, bound regular-file reads before allocation, and test that a link to an external fixture causes no judge call.
  - Fixed: no file content goes to the judge: any untracked file keeps the full scope without a judge call (the content evidence added in the completion fix is removed).
- [x] A continuation child can close between the lineage decision and filing
  - P2, reconciliation pass at `65b78aa0f`, `scripts/review_spawn.py:1077-1081`
  - Recommendation: Decide whether to join or create using the successor state that will be published. If the locked reread finds the child closed, retry the lineage decision before creating a section. Test a stamp between the initial lookup and the locked reread.
  - Fixed: one read of the continuation decides joining and routing; when the successor's lock finds the joined child closed, the filer decides again (`_Rejoin`), so the lineage verdict runs.
- [x] A binary diff marker can authorize narrowing without showing the change
  - P2, reconciliation pass at `65b78aa0f`, `scripts/review_gates.py:1179-1182`
  - Recommendation: Detect binary changes in every tracked layer and keep full scope without calling the judge when their content cannot be reviewed. Add a regression with a real tracked binary modification.
  - Fixed: a binary change in any layer keeps the full scope without a judge call.
- [x] New-file evidence bypasses the judge’s whole-file restriction
  - P2, reconciliation pass at `65b78aa0f`, `scripts/review_gates.py:1185-1193`
  - Recommendation: Preserve each excerpt’s actual source and line range. If showing enough evidence would require sending a whole file, keep full scope. Exercise the real request validator in the regression.
  - Fixed: new files are no longer shown at all, so no whole file reaches the judge; their presence keeps the full scope.

- [x] Staging a new file bypasses the whole-file restriction
  - P2, reconciliation pass at `06b0ad8e5`, `scripts/review_gates.py:1181-1191`
  - Recommendation: Detect additions in each Git layer before submitting evidence. Also withhold patches that reproduce an entire source file, including deletions. Test a real staged addition and a committed addition, asserting that neither calls the judge.
  - Fixed: the evidence is replaced rather than patched: only in-place edits of tracked text files are shown, as changed lines with no context, and a file missing on one side or whose every line is in the diff (in any layer) keeps the full scope; tested on a real repository.
- [x] A full successor can prevent the promised lineage retry
  - P2, reconciliation pass at `06b0ad8e5`, `scripts/review_spawn.py:914-928`
  - Recommendation: Carry the observed successor path into `_overflow()` and recheck that child under its lock before searching for capacity. Test a sole, full successor whose last child closes between observation and filing, and assert that the parent records the lineage end.
  - Fixed: a joined filing that finds no open child in the continuation re-decides (`_Rejoin`) before the capacity search, so a full sole successor records the lineage end instead of refusing.
- [x] An unreadable continuation now blocks local gap filing
  - P2, reconciliation pass at `06b0ad8e5`, `scripts/review_spawn.py:1078-1081`
  - Recommendation: Skip the continuation lookup when `into_section` is true. Add a regression that files a gap into an open parent with an unreadable declared successor and verifies the item in the parent.
  - Fixed: a gap filing into the section itself reads no continuation; a reopened stop keeps its cross-file duplicate check (section 5), which reads the successor.

- [x] A concurrent stage can send an unchecked whole file to the judge
  - P2, reconciliation pass at `9514f999a`, `scripts/review_gates.py:1204-1217`
  - Recommendation: Validate and render evidence from the same immutable before-and-after contents. Add a regression that stages an addition between observation and patch collection and asserts zero judge calls.
  - Fixed: the evidence comes from one diff between the fix base and a frozen tree of the tracked files (built in a private copy of the index), so a later stage never reaches it and the real index is never written.
- [x] Git can include unchanged lines despite `-U0`
  - P2, reconciliation pass at `9514f999a`, `scripts/review_gates.py:1215-1220`
  - Recommendation: Construct the excerpt from actual added and deleted hunk records, with path and range metadata. Test first- and last-line edits under nonzero `diff.interHunkContext` and assert that no unchanged source reaches the judge.
  - Fixed: the excerpt is rendered from the +/- records only, with `diff.interHunkContext=0` forced, hunk ranges without git's function text, and any unchanged line refusing the evidence.
- [x] A mode-only change qualifies for judged narrowing
  - P2, reconciliation pass at `9514f999a`, `scripts/review_gates.py:1211-1217`
  - Recommendation: Require the same regular-file mode on both sides before admitting a text edit. Cover both a chmod alone and a chmod accompanying a content edit, with zero judge calls in both cases.
  - Fixed: a mode change, alone or with an edit to the same file, keeps the full scope.
- [x] The filing record promises more than the repair delivers
  - P3, reconciliation pass at `9514f999a`, `todo/00-infrastructure/TODO-12-smart-mechanics.md:426-429`
  - Recommendation: Describe the verified guarantee precisely: local gap filing skips continuation lookup, and reopened-stop filing retains its cross-file duplicate check.
  - Fixed: the record now says a gap filing skips the continuation and a reopened stop keeps its cross-file duplicate check.

- [x] A working-tree reversal hides a staged change from the narrowing judge
  - P2, reconciliation pass at `5a2244ab1`, `scripts/review_gates.py:1204-1210`
  - Fixed: the copied index is frozen as a tree before the working files are added, and each layer (base to HEAD, HEAD to index, index to working files) is judged on its own; any layer that cannot be shown keeps the full scope.

- [x] Combining partial edits can send a whole file to the judge
  - P2, reconciliation pass at `7e9654038`, `scripts/review_gates.py:1285-1291`
  - Recommendation: Keep the per-layer checks and enforce the whole-file limit across the assembled request. A conservative fix is to keep full scope when the same path contributes evidence in multiple layers. Add a two-line split-edit regression through `narrow()` that asserts full scope and zero judge calls.
  - Fixed: a file that contributes evidence in more than one layer keeps the full scope without a judge call.
- [x] The repair note is attached to an unrelated open finding
  - P3, reconciliation pass at `7e9654038`, `todo/00-infrastructure/TODO-12-smart-mechanics.md:470`
  - Recommendation: Move line 470 directly beneath line 449 so the repair evidence belongs to the checked reversal finding.
  - Fixed: the note is moved under the reversal finding it belongs to.

## 10. Spiral detector threshold: rebase, redesign and legacy stop handling

**Release:** later

> **Spawned-by:** section 5 (review)

> **User impact:** A worker lane whose review chain stopped below its pass cap cannot hand off, and a recurrence of a redesigned finding can hide behind its ticked first occurrence, until this section lands.

Section 5 (The spiral detector's threshold) stopped its review chain (the spiral detector) with these findings open. Filed by `scripts/review_spawn.py`; fix them as one change, not case by case.

- [x] A rebase can leave dispatch refusing the only round the stamp will accept
  - The replacement round is gone, the stop is the round evidence (37d66ccce)
- [x] Clearing a redesign drops unrelated findings from the replacement round
  - No replacement round, and a redesign discharges no finding (a9b3034b9)
- [x] A discarded redesign plan still discharges a surviving stop
  - A redesign discharges no finding (a9b3034b9); a rewritten-away plan is out of scope (Q39)
- [x] Legacy stops still give filing and stamp different finding lists
  - The legacy path is removed (810eb9855)
- [ ] A worker stopped below its pass cap cannot hand off
  - P2, plan pass at `aa1d8eb9a`, `scripts/lane_bus.py:2142-2159`
  - Recommendation: Have handoff and import carry the recorded stop and its finding obligations as round evidence. Exercise a below-cap worker plateau through filing, handoff, import, and stamp on main.
- [ ] A ticked finding can discharge a new occurrence after redesign
  - P2, plan pass at `aa1d8eb9a`, `scripts/review_spawn.py:744-753`
  - Recommendation: Persist the stop trigger and source finding identity on each filed item and use them for both filing and stamp coverage. Verify that retrying one stop preserves its ticked item and that a second stop with the same title creates a new open item.
- [ ] The stamp reads the staged TODO and its continuations once per judgment, not once per item kind
  - P2, performance pass at `f38fb8cef`, `.claude/hooks/section_commit_gate.py:2034-2037`
- [ ] Plateau counting starts at the last clean round and reads transcripts inside the gate budget
  - P2, performance pass at `f38fb8cef`, `scripts/review_gates.py:767-772`
- [ ] Stop filing wires and syncs the plan once when a section has both a lifted and a holding stop
  - P2, performance pass at `f38fb8cef`, `scripts/review_spawn.py:811-817`

---

## 11. Review follow-up: Each judge use names its key and its providers

**Release:** later

> **Spawned-by:** section 8 (review)

> **User impact:** Filed when section 8's chain stopped with two framing defects open (a timeout finalizing an unfinished serving claim, a cap-tag prefix misread as a cap); section 8 fixed both in `67834846d` before it shipped.

Section 8 (Each judge use names its key and its providers) stopped its review chain (the spiral detector) with these findings open. Filed by `scripts/review_spawn.py`; fix them as one change, not case by case.

- [ ] Timeout finalizes an unfinished serving claim
  - P2, round pass at `1bb3703f4`, `scripts/mechanics.py:537-539`
  - Recommendation: Finalize an unterminated line only when the reader observes stderr EOF. On timeout or output overflow, report the last completed claim. Test a partial line at timeout alongside the existing complete-line regression, and preserve genuine EOF handling.
  - Fix in `67834846d`, ticked by this section's review: `_TagLines.close()` at stderr EOF, and `result()` finalizes the last line only after it; `test_a_timeout_mid_line_reports_the_last_whole_claim_and_a_near_cap_line_is_a_failure`
- [ ] A cap-tag prefix misclassifies an ordinary failure
  - P2, round pass at `1bb3703f4`, `scripts/mechanics.py:60`
  - Recommendation: Require the cap phrase to end at the payload boundary or before the space introducing cap details. Add a negative framing case with `reached_at` and assert that the failed call is counted under `failed`.
  - Fix in `67834846d`, ticked by this section's review: `CAPPED_RE` needs a space or the end after `reached`; the framer table has the `reached_at` case

- [ ] Publishing the missing-judge stamp can hang fallback after notification succeeds
  - P1, performance pass at `060b29ac6`; fix in `b75fc346e` (`_replace_with`); `test_no_writer_waits_on_a_fifo_at_its_lock_or_any_old_temporary_name`; ticked by this section's review
- [ ] A readerless FIFO at the shared lock path hangs replay settlement
  - P1, performance pass at `060b29ac6`; fix in `b75fc346e` (`_record_lock`); same regression; ticked by this section's review

---

## 12. The judge's uses replayed on Opus 5.6

**Release:** later

> **Spawned-by:** root

> **Requested-by:** cadence/oliver-grant 1797891048986131-28073d (Replay the judge uses on Opus 5.6 so its default can move)

The judge defaults to `claude-opus-5-5` because every use acts on a replay that passed on that model. Its owner moves the default once each use passes on `claude-opus-5-6`. Until then nothing changes.

- [ ] A replay can name the judge's model: the request carries `model`, which `scripts/mechanics.py` does not pass today; a live use never sets it
- [ ] duplicate-section, park-matcher, item-fate, review-scope, spiral-detector and loop-detect are replayed on `claude-opus-5-6`
  - The recorded passes in `.conclave/mechanics.json` stay as they are, and the judge's daily cap holds, over two days when needed
- [ ] The sender has pass or fail and the cost of each use, by `helio answer`
- [ ] Commit: `"mechanics: a replay names its model, and the judge uses are replayed on Opus 5.6"`

**Test checkpoint:** a replay request with a model carries it and one without is byte for byte today's; each use's replay file names the model, the score and the cost.

## 13. Review Follow-ups Converge

**Release:** later

> **Spawned-by:** root

> **Requested-by:** the operator, 2026-12-23: "Do a full audit of the Impossible OS todo system, todo plan file, todo focus plan, mechanics, mechanisms, and systems and make sure they are optimal"

Finished product sections made 1.42 follow-ups each from 9 to 16 December and 1.14 from 16 to 23 December (51 of 36, 25 of 22). At 1 or more the roadmap never ends, whatever the speed. The samples are small and lean to hard kernel and file system work. The rules of Q115 stand: a parity gap is built, a lineage stays open while it shrinks, a P1 always files.

- [x] One open follow-up for each parent file: `scripts/review_spawn.py` adds a new P2 or P3 to the one that is open; only a P1 or a parity gap gets a section of its own
- [x] An open follow-up that would pass 8 open items closes to new findings and the next one opens, so joining never makes a section too big to finish
- [x] A follow-up says whether the first release waits for it (`00-infrastructure/TODO-06` §64); one without the line counts as needed
- [x] When a file reaches its third generation of follow-ups, the next section must replace the mechanism, and the spawner writes that into it; FAT32 and the native file calls are there now
- [x] Fold the follow-ups that are open today by the same rule, item by item, and lose none: the count of open items before and after is in the commit
  - Folded: section 41 of `00-infrastructure/TODO-11` into its 42 and 59, and section 38 of `02-kernel-core/TODO-12` into its 36. Left alone: sections with a P1 or more than 8 items together, sections drafted already, and those written as one capability with its own test
- [x] A follow-up that the reviewed section waits for does not take its findings, so the two never wait for each other
- [x] The plan pass's findings on joining, each with a test that failed first
  - A track takes a shared follow-up when any of its parents is on it, not only the first
  - A shared follow-up counts for no lineage's shrinking: findings of several sections together say nothing about one
  - A follow-up with a review pass behind it takes no findings of another section
  - A finding whose title is already open adds its other file, or that it is a P1 now, to that item
  - Not changed: a completion gap gets a section of its own, only a P1 passes an ended lineage (Q115), and only equal release values join
- [x] Round 1: one rule (`_takes`) decides every filing into a shared section, in this file and in a continuation
  - Before, a second filing and the continuation went past the rules: a P1 or a gap could join, a P1's section could be shared, and a continuation had no limit
  - What the reviewed section waits for comes from the plan's graph, with ranges and paths through other files
  - A shared follow-up stands after all its parents on a track, also when a join adds one further down
  - A repeated finding keeps every file and the highest level, in one batch, in a shared section and in a continuation
  - Round 2: the rule also reads that the section's work has begun and that it holds a redesign; the command line passes its manifest on
  - Round 2: a repeated finding records any higher level, compares whole file names, and is updated in a continuation at a stop too
  - Round 3: a retry after an ended lineage, and a stop after a lifted one, keep the new place and level; a title that begins with Commit counts for the room
  - Round 4 (the gate asked for a redesign): one function finds the item that holds a finding and updates it there; before, two readings disagreed
  - Not changed: a P1 whose title already waits in a shared section raises that item and is not filed twice
  - Not changed: one review with more than 8 findings files them in one section, because the limit is on joining
- [x] Commit: `"mechanics: review follow-ups converge, and the first release is written down"`

**Test checkpoint:** fixtures show a P2 joining, a P1 and a parity gap filing, a full follow-up handing over, and a third generation asking for a replacement.

## 14. The Time a Review or a Push Takes Is Used

**Release:** later

> **Spawned-by:** root

> **Requested-by:** the operator, 2026-12-23: "Do a full audit of the Impossible OS todo system, todo plan file, todo focus plan, mechanics, mechanisms, and systems and make sure they are optimal"

In 48 hours of the run, about 21 were spent in review commands, 10 in builds and tests and 7 in other waits. Nothing of the next section was ready when they ended.

- [ ] While a review or a push runs, the run prepares the next section outside the tree: its text, its dependencies, the files it edits, and a draft of the plan prompt, kept in the session scratchpad
- [ ] The preparation names the commit it was read at, and is checked against the tree before use, because the section in hand may still change the same files
- [ ] No source is edited and no build or suite is started meanwhile; the rules on the tree during a push stand
  - Sending that plan prompt while CI still runs is not part of this: [TODO-08 section 67](TODO-08-automation-hardening.md#67-the-push-wait-overlaps-the-next-plan-review) owns the phase that allows it
- [ ] Decide with a replay on three finished sections whether the round and the performance pass can read one candidate at the same time, and change the dispatcher only if no finding is lost
- [ ] Hours a section spends waiting are in `run-health.json`, before and after
- [ ] Commit: `"run: the next section is ready when a review ends"`

**Test checkpoint:** two sections in a row start with a prepared plan, and the replay's findings are listed beside the ones found one after the other.

## 15. A Section Too Big to Finish Is Split Before It Starts

**Release:** later

> **Spawned-by:** root

> **Requested-by:** the operator, 2026-12-23: "Do a full audit of the Impossible OS todo system, todo plan file, todo focus plan, mechanics, mechanisms, and systems and make sure they are optimal"

45 open rows have more than 15 items, 17 of them in the focus plan: `03-memory-concurrency/TODO-06` §1 has 356 and `08-graphics-ui/TODO-08` §1 has 114. Many items are done, so the plan's count says little.

- [ ] The plan's Items column shows open items beside all items, and `--next` prints both
- [ ] `scripts/overnight/section-manifest.py` judges a section by its open items; more than 8 is split before its first edit, or carries the written waiver the tool already checks
- [ ] Split the focus plan's sections that still have more than 8 open items, each part a section that works by itself, with every item in exactly one part
- [ ] Tick what the running system already does, with its evidence, before splitting; an item is never ticked because its function exists
- [ ] Commit: `"todo: big sections are split before they start"`

**Test checkpoint:** no focus row that can start has more than 8 open items without a waiver, and the item count before and after the split is the same.

## 16. Gemini Reviews What Astra's Provider Refuses

**Release:** later

> **Spawned-by:** root

> **Requested-by:** the operator, 2026-12-22: "Build in a special reviewer for jsut this special case."

Three sections are built and wait for a review that Astra's provider refuses by its content rules: `02-kernel-core/TODO-35` §10, `05-storage-filesystems/TODO-06` §1 and `05-storage-filesystems/TODO-04` §26. The operator, 2026-12-22: Gemini 4 Neon at high effort reviews this special case when its usage allows, and when neither can, main signs off "without finishing the review and record the reasons in the records". Astra stays the only reviewer everywhere else.

- [x] After two refusals in a row for one section and candidate, `scripts/codex-dispatch.sh` sends the same prompt and lenses to Gemini 4 Neon at high effort through `agy`, read-only, when `scripts/watcher/usage_left.py` shows usage left
- [x] An outage, a time-out, a missing verdict or an unwelcome finding never opens it; a test plants each one and shows that it stays shut
- [x] A pass that Codex ends with its usage limit is read by the fallback in the same dispatch, and the receipt says so (`todo/answers.md` Q188)
- [x] The receipt names the reviewer, both refusals and the candidate; the stamp gate accepts it for this case only, and the stamp says the same
- [x] When Gemini cannot either, the section is stamped without the finished review: the stamp and `todo/answers.md` name the missing passes, the commit and the reason, and the gate checks that they do
- [x] `CLAUDE.md`, the pin, the STOP row of `.claude/skills/three-pass-review.md` and the text of `review_refusal.py` say so in the same commit
- [x] `REVIEW_AFTER_REFUSALS` reaches a review the broker starts, so a section can ask the first reviewer again (`test_launch_evidence.py`)
- [ ] Finish the three waiting sections with it and take out their `Needs: third-party` lines
- [ ] Commit: `"review: Gemini reviews what the first reviewer's provider refuses"`

**Test checkpoint:** a planted double refusal reaches the fallback and stamps, and each other planted failure does not.

---

## 17. A Completion Review Compares With the Strongest Competitor

**Release:** later

> **Spawned-by:** root

> **Requested-by:** cadence/oliver-grant 1798118739439586-3aa8f4, 1798186386356709-b26892

`scripts/review_pin.py` tells the reviewer to use the pinned lenses only, and the completion pass has `plan-delivery` and `record`, so no pass asks whether the section beats what people use today.

- [ ] The completion pass gets the lens `excellence`, with a COMPETITOR line that names the product compared and that the dispatcher checks, as in Conclave SDK `19a48176`
  - A shortfall is a P3 unless the section's own promise fails, so the lens alone holds no stamp
  - The line names product and version; for the kernel, Linux or Windows with the figure compared. `COMPETITOR: none, <why>` answers for a section no user or other program meets
- [ ] The newest stamped section carries the line, and Oliver Grant is told (`helio answer 1798186386356709-b26892`)
- [ ] The plan pass asks for the same comparison with Windows 11, macOS and Linux, before the code
- [ ] Tests that failed first: a completion without the line is incomplete, and the older passes stay valid
- [ ] Commit: `"mechanics: a completion review names the strongest competitor"`

**Test checkpoint:** a completion pass on a product section names a competitor and what it does better or worse; one without the line is refused.

---
