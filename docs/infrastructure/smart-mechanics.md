<!-- docs: covers=todo/00-infrastructure/TODO-12-smart-mechanics.md sources=scripts/mechanics.py,scripts/review_gates.py,scripts/overnight/loop_detect.py,scripts/overnight/todo_judge.py,scripts/overnight/replay/mechanics/replay.py,.conclave/mechanics.json reviewed=2026-12-04T22:50 -->
# Smart Mechanics: the Judge Uses

The smart mechanics are the places where the repository's own scripts used to get a judgment wrong with a regex or a fixed rule: matching a repeated finding class, scoping a review, spotting a duplicate section, matching a park to its answer and telling a loop from a wait. Each one is a deterministic script that asks the Conclave judge one narrow question and decides for itself. They were built in [Smart mechanics: dispatcher gates and the judge uses](../../todo/00-infrastructure/TODO-12-smart-mechanics.md#2-smart-mechanics-dispatcher-gates-and-the-judge-uses) from the operator's handover of 2026-11-28.

## How does a use call the judge?

Through `scripts/mechanics.py`. `ask(use, question, evidence, schema)` runs the judge by path (`[mechanics] judge` in the untracked `.conclave/local.toml`, else `CONCLAVE_JUDGE`), with the request on standard input, in its own process group under a deadline. It returns the answer when the judge exits 0 or 3 and it matches the schema; anything else returns `None` and the caller keeps its behaviour without the judge. Exit 3 means the judge answered from the subscription fallback for the first time, and the caller posts one Heliograph note.

The judge itself is Conclave-SDK's `global/mechanics/judge.py`: Opus 5.5 at effort medium, a cache keyed by the request, a spend ledger and a subscription fallback at $180 (`todo/answers.md` Q67). Its key lives in `~/.conclave/secrets/anthropic-mechanics.env`; nothing in this repository reads or passes a key, and `ask()` gives the judge only the environment it needs to run (`mechanics.JUDGE_ENV`: path, home, locale, temporary and XDG directories), so no credential the caller holds, such as the run's alert URL, reaches it.

The judge's output is drained through pipes while it runs, never written to disk: past `OUTPUT_LIMIT` (no answer is that long) or the deadline, its whole process group is killed at once. Callers bound their judge time: `deadline=` shares one budget across several calls, the dispatcher's gate subcommands each get `review_gates.GATE_BUDGET_SECS` (90 s, while it holds the section lock), the commit hook's duplicate check `todo_judge.DUPLICATE_BUDGET_SECS` (60 s for every section a commit adds, with one roadmap index built per commit), and the heartbeat's loop question `loop_detect.JUDGE_SECS` (150 s, inside its 300 s tick). A cached answer returns at once; a call cut off by its budget is a failed call, so the caller keeps its behaviour.

Every use also passes `accept=`, its check of the whole answer against what it asked (indices inside the request, one entry per item, names that are not blank); an answer it does not accept is a failure like any other, so no caller acts on part of an answer.

Evidence is excerpts only. `excerpt()` and `lines_excerpt()` cap what they carry, and `check_request()` refuses a request with an excerpt over 6,000 characters, more than 40 excerpts, or an excerpt that is a whole repository file.

## When does a use act?

Only after its replay passes. `.conclave/mechanics.json` records, per use, `{"replay": "passed", "evidence": "<path>", "at": "<date>"}`; until a use is recorded there, it logs what it would have done (`.claude/state/mechanics-report.jsonl`, or the reviews directory for the dispatcher's gates) and changes nothing. Every decision a use reaches is logged with `acted: true|false`, and `python3 scripts/mechanics.py --status` reads the acting record and both logs and says, per use, whether it acts, how often it acted and how often it only reported. `python3 scripts/overnight/replay/mechanics/replay.py <use> --record` runs a replay on this repository's history and records a pass; each replay writes its evidence beside the script. Cadence's `oliver_mechanics` job reads the same record to roll the uses out to the other repositories.

| Use | Where | Judge | What it does once it acts |
| --- | --- | --- | --- |
| `one-pass` | `scripts/codex-dispatch.sh` | no | refuses a pass while another pass of the section runs (a lock held for the pass), and a creditable same-kind pass on an identical candidate unless the prompt carries `rejected:` |
| `design-gate` | dispatcher and commit gate | no | refuses a round, and the stamp, while the section's newest design from the Conclave Antigravity design hook has no plan pass that ended below blocking |
| `spiral-detector` | dispatcher | yes | stops a review chain when two consecutive fixes landed the same finding class, or three rounds went by without a fall in blocking findings; the judge sorts the open findings, outside ones are filed at once, and the exit is a clean plan pass opening `Redesign of: <trigger>` or a `Spawned-by` follow-up |
| `smart-exit` | dispatcher | yes | ends a stopped chain whose open findings the judge sorts as all nit-picking: no round, nothing filed, the section stamps on its closing passes; until it acts, nit findings are filed like any other |
| `review-scope` | dispatcher | yes | puts a threat model and the rejected-classes list after the marker line of each pass's prompt; never removes a lens or a file |
| `duplicate-section` | `scripts/todo-staged-check.py` | yes | warns when a new `## N.` section looks like an existing one, in any state or domain; never refuses |
| `park-matcher` | `scripts/overnight/stale_parks.py --match-answers` | yes | proposes the `awaiting-answer (Qn)` stamp edit for a Deferred park the judge matches to a recorded decision; the session that owns `todo/` applies it and the triage oracle's exact rule opens the park (the fixpoint refusal on closed parks points here). The script never writes a roadmap file |
| `loop-detect` | `scripts/overnight/heartbeat.sh` | yes | nudges a busy run session that has itself run for 45 minutes with no commit, receipt or roadmap change and that the judge says is repeating, naming the loop; only the session and pane the judge looked at receive it, and tmux types it only if no writable client shows that pane and its input is on |

The worker diff pre-read for the Orchestrator (handover use 4b) waits for the Claude Orchestrator switch.

## What does the dispatcher record?

Every pinned receipt now carries `dirty_paths` (a JSON array of what differed from HEAD at launch) and `dirty_overflow`. A plan pass may carry `design_sha256` (the dispatcher hashes the hooked design itself and points the reviewer at a snapshot of those bytes), `redesign_of` and `inherit_base`. A redesign plan, and a hooked design plan after the section's first plan, keep the section's start (`review_pin.plan_start`), so a late plan never shrinks the range the next pass reviews. Receipts written before the checkout moved to `~/impossible/OS` name their transcripts by the old path; `review_pin.resolve_log` finds them in this checkout's reviews directory.

## How does the spiral detector decide?

Statelessly, at every round dispatch, from the receipts ([the spiral detector's threshold](../../todo/00-infrastructure/TODO-12-smart-mechanics.md#5-the-spiral-detectors-threshold), operator rules of 2026-12-04, Q106). A chain stops on either of two triggers:

- **Two consecutive fixes landed one class.** A blocking finding of the newest round sits in lines the last fix added (`git blame`), and the judge says it repeats a finding of the previous round that sat in lines the fix before added. One fix repeating an earlier class is not a stop: on receipts that read commits that shape fired in three of five converging chains. A finding cites a path as written; an absolute path from a checkout that has since moved is read as its longest suffix that exists at the reviewed head.
- **A plateau.** Three rounds without a fall in blocking findings, counted from the last clean round.

A stop is recorded in `stops.jsonl` beside the reviews manifest, and the judge sorts each open finding: a defect in the mechanism the section built, a defect outside the section, or nit-picking. Outside findings are filed at once (`review_spawn.py --stop`). The exit is a plan pass whose body opens `Redesign of: <trigger>` with `Replaces:`, `Class:` and `Regression:` lines, which discharges the mechanism findings, or a `Spawned-by` follow-up that files them. After a cleared redesign, the redesigned class coming back (asked first and alone) or a second plateau admits only the follow-up. The stamp checks that every finding a stop obliges the section to file is a checklist item of a section it spawned.

Every recorded stop counts, on whatever history, so dispatch, filing and the stamp never disagree and no finding a stop obliges is dropped. The sort sees every complete pass on the stopped candidate (its head, index and working tree), not only the round that tipped it. The recorded stop is the chain's round evidence at the stamp, whatever tree or history its round read, since the dispatcher refuses every later round; the performance and last passes must still read the candidate. A recorded stop holds in the endgame too, and after its use's replay record is withdrawn. A cleared redesign lifts only the round loop: the stop's findings are then filed as items of the reopened section itself, ticked as the redesign fixes them, and a holding stop's go to its follow-up; the stamp takes each finding in either place. Only a redesign plan whose fields were checked and whose class was recorded names its trigger on the receipt, so only it can clear a stop. Filing and the stamp read one list (`review_spawn.stop_findings`); every stop carries its findings, since a wave that cannot be read records no stop. A redesign's class is tested again only on a wave reviewed after the plan that cleared it. While `smart-exit` does not act, nit-picking is filed whatever exit the writer takes; a redesign discharges only the mechanism findings.

The replay (`replay.py spiral-detector`) pins each expected label with the record behind it, and changes a label only on a newly found record. Its held-out set, labelled before the judge saw it and never tuned against, is the five spirals the watcher steered by hand and the old automation-hardening section 92 (now [the integration-checks section](../../todo/00-infrastructure/TODO-11-lanes-and-integration.md#19-integration-checks-follow-the-paths-a-batch-touches)), which must stop by its ninth round; it stopped at its third.

## When does a stopped chain end with nothing filed?

When every open finding is nit-picking, and only once the `smart-exit` use acts. The judge sees the section's text and the `todo/answers.md` decisions recorded against it, as they stood at the reviewed head, plus the Q39 rule that a finding needing input written to fool a heuristic check is nit-picking. Its replay (`replay.py smart-exit`) must end the two section-commit gate test wiring waves the operator ruled contrived in Q39 and none of five real waves. On 2026-12-04 it ended neither Q39 wave: it called one finding of each a mechanism defect (the `if false; then $(CC)` case among them). So it does not act yet: a would-be end is logged as `would_end`, and its nit findings are filed like any other.

## What happens near the pass cap?

From three passes before the section's cap (17 of 20, or 52 of 55 on the kernel and boot tier; `review_gates.endgame_at`) the new refusals step aside and the existing cap rules own the section (`todo/answers.md` Q70). A wave runs one pass at a time ([the review loop](../../.claude/skills/three-pass-review.md#the-review-loop), Q68).

## What can these not do?

- The spiral detector blames committed lines only: a finding on a path that was dirty when its pass launched is not attributed.
- The spiral detector judges only the newest reviewed head: a clean pass on a newer head admits the round even if the head before it repeated a class (the serial wave runs the round first, so this needs a writer off the procedure).
- The judge's sort decides which stop findings are filed at once (outside) and which a redesign discharges (mechanism); the replay does not yet measure that split on its own, only that real findings are never called nit-picking.
- The judge never reviews: no use writes a receipt, counts toward a cap or stands in for an Astra pass, and none grades, sorts or drops a finding.
