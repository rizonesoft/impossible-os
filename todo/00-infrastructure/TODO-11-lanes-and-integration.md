---
schema_version: 1
id: lanes-and-integration
domain: 00-infrastructure
status: active
title: "TODO-11 -- Lanes and Integration"
---

# TODO-11 -- Lanes and Integration

> **Goal:** The record of the lane system, which ran from 2026-11-20 and was removed on 2026-12-16 ([section 61](#61-the-lane-system-is-removed-main-builds-everything)), and the open findings in the parts that stay: the watcher, the plan tracks, the imports and the check receipts.

> **Moved:** these sections were sections of [TODO-08 -- Automation Hardening](TODO-08-automation-hardening.md) until 2026-12-04, when the operator split that file by subject; their old numbers are in the table below and every reference was rewritten.

## Inputs

- [TODO-08-automation-hardening.md](TODO-08-automation-hardening.md) -- the automation file these sections came from

## Implementation Order

| ⭐  | Order | Section | Deliverable                                                                                                                                | Depends On                                | Status |
| --- | :---: | :-----: | ------------------------------------------------------------------------------------------------------------------------------------------ | ----------------------------------------- | :----: |
| ⭐  |   1   |   §1    | Two engines, one gate set: the lane policy                                                                                                 | --                                        |  [x]   |
| ⭐  |   2   |   §2    | The lane map and the commit check                                                                                                          | §1                                        |  [x]   |
| ⭐  |   3   |   §3    | Section claims on origin                                                                                                                   | §2                                        |  [/]   |
| ⭐  |   4   |   §4    | One push queue for every lane                                                                                                              | §2                                        |  [/]   |
| ⭐  |   5   |   §5    | Extra lanes stay light                                                                                                                     | §4                                        |  [/]   |
| ⭐  |   6   |   §6    | The lane command and the userland lane                                                                                                     | §3, §4, §5                                |  [/]   |
| ⭐  |   7   |   §7    | The run knows its lanes                                                                                                                    | §6                                        |  [/]   |
| ⭐  |   8   |   §8    | The Neon driver and its task queue                                                                                                         | §6                                        |  [/]   |
| ⭐  |   9   |   §9    | No lane fault is silent                                                                                                                    | §6, §8                                    |  [/]   |
| ⭐  |  10   |   §10   | Desktop shortcuts for the lanes                                                                                                            | §6                                        |  [/]   |
| ⭐  |  11   |   §11   | Ready UI surfaces go to Neon                                                                                                               | §8                                        |  [/]   |
| ⭐  |  12   |   §12   | Lanes pilot                                                                                                                                | §7, §9, §10                               |  [/]   |
| ⭐  |  13   |   §13   | A lane's ship is judged by its Astra receipt                                                                                               | §2                                        |  [/]   |
| ⭐  |  14   |   §14   | Four-lane Antigravity workflow and parallel test runner                                                                                    | §2                                        |  [x]   |
| ⭐  |  15   |   §15   | Single-transaction lane lifecycle redesign                                                                                                 | §14                                       |  [x]   |
| ⭐  |  16   |   §16   | The Claude Orchestrator switch: the runner on main, three agy worker lanes                                                                 | §15, TODO-08 §77, TODO-12 §3, TODO-08 §82 |  [/]   |
| ⭐  |  17   |   §17   | The lane lifecycle's recurring costs                                                                                                       | §15                                       |  [/]   |
| ⭐  |  18   |   §18   | Review receipts bind to the diff, and workers run the whole chain                                                                          | §16                                       |  [x]   |
| ⭐  |  19   |   §19   | Integration checks follow the paths a batch touches                                                                                        | --                                        |  [x]   |
| ⭐  |  20   |   §20   | The scripted integrator's shadow cycle                                                                                                     | §18, §19, TODO-12 §5                      |  [x]   |
| ⭐  |  21   |   §21   | The runner hands integration to the integrator                                                                                             | §24                                       |  [x]   |
| ⭐  |  22   |   §22   | Receipt binding and worker handoff: transcript, lock and manifest fixes                                                                    | §18                                       |  [x]   |
| ⭐  |  23   |   §23   | Integration check scope: path equivalence, stalled checks and guest locks                                                                  | §19                                       |  [x]   |
| ⭐  |  24   |   §24   | The scripted integrator lands live batches                                                                                                 | §28                                       |  [x]   |
| ⭐  |  25   |   §25   | The integrator names a red batch's culprit and starts with the lanes                                                                       | §24, TODO-12 §8                           |  [x]   |
| ⭐  |  26   |   §26   | Shadow cycle: Git config isolation and rollback reporting                                                                                  | §20                                       |  [x]   |
| ⭐  |  27   |   §27   | The lane bus serves an integrator checkout                                                                                                 | §20                                       |  [x]   |
| ⭐  |  28   |   §28   | The integrator builds stamped live candidates                                                                                              | §27                                       |  [x]   |
| ⭐  |  29   |   §29   | Shadow report: landing survival check and rollback detection -- 5 left when its review chain stopped                                       | §26, §27                                  |  [x]   |
| ⭐  |  30   |   §30   | Lane bus: stale calls must not overwrite newer landing receipts -- 13 left when its review chain stopped                                   | §27                                       |  [x]   |
| ⭐  |  31   |   §31   | Shadow report: bounded line alignment -- 2 left when its review chain stopped                                                              | §29                                       |  [/]   |
| ⭐  |  32   |   §32   | Integrator checkout: symbolic targets and Git metadata trust -- 3 left when its tip-hold class reopened                                    | §30                                       |  [/]   |
| ⭐  |  33   |   §33   | Live candidates: ambiguous handoff records and stamp cost -- 11 left at the review cap                                                     | §28                                       |  [x]   |
| ⭐  |  34   |   §34   | Scripted integrator: interrupted returns, rollback classing and push target -- 8 left when its landing classes reopened                    | §24                                       |  [/]   |
| ⭐  |  35   |   §35   | Scripted integrator: rollback and polling performance -- 8 left at the review cap                                                          | §24                                       |  [/]   |
| ⭐  |  36   |   §36   | Live candidates: Git read failures and deadline misclassification -- 2 left when its review chain stopped                                  | §33                                       |  [/]   |
| ⭐  |  37   |   §37   | A handoff that changes an item count still carries its review chain                                                                        | §21, §33                                  |  [/]   |
| ⭐  |  38   |   §38   | Temporary lanes 11 to 13 for focus-plan work, with strict pins                                                                             | §16                                       |  [x]   |
| ⭐  |  39   |   §39   | Every lane, 1 to 16, is known to the integrator and the watcher                                                                            | §38                                       |  [x]   |
| ⭐  |  40   |   §40   | Lane 14 joins the lane system: a Codex writer reviewed by Astra, with the Neon plan look                                                   | §38                                       |  [x]   |
| ⭐  |  41   |   §41   | Review follow-up: Temporary lanes 11 to 13 for focus-plan work, with strict pins -- 10 left after its review chain stopped                 | §38                                       |  [/]   |
| ⭐  |  42   |   §42   | Review follow-up: Every lane, 1 to 16, is known to the integrator and the watcher -- 4 left when its review chain stopped                  | §38, §39                                  |  [ ]   |
| ⭐  |  43   |   §43   | New SDK needs never block a commit                                                                                                         | --                                        |  [x]   |
| ⭐  |  44   |   §44   | Every imported source updates itself                                                                                                       | §43                                       |  [ ]   |
| ⭐  |  45   |   §45   | Lane 5's engine is one line of the map: Codex while it has quota, Gemini otherwise                                                         | §40                                       |  [x]   |
| ⭐  |  46   |   §46   | A worker builds a row that touches an orchestrator-only file; main lands that file                                                         | §40                                       |  [x]   |
| ⭐  |  47   |   §47   | Every Codex session is held like the others: a Stop hook and a heartbeat                                                                   | §40                                       |  [x]   |
| ⭐  |  48   |   §48   | Review follow-up: Lane 5's engine is one line of the map: Codex while it has quota, Gemini otherwise -- 1 left at the review cap           | §45                                       |  [/]   |
| ⭐  |  49   |   §49   | Codex lanes exclude networking and security rows and hand off filter refusals                                                              | §45                                       |  [/]   |
| ⭐  |  50   |   §50   | A clean tools checkout kept at origin/main for lane machinery                                                                              | §21                                       |  [/]   |
| ⭐  |  51   |   §51   | Manual lanes 17 (Claude), 18 (Codex), and 19 (Gemini) for hands-on operator work                                                           | §39                                       |  [x]   |
| ⭐  |  52   |   §52   | Review follow-up: A worker builds a row that touches an orchestrator-only file; main lands that file -- 9 left at the review cap           | §46                                       |  [ ]   |
| ⭐  |  53   |   §53   | Review follow-up: Manual lanes 17 (Claude), 18 (Codex), and 19 (Gemini) for hands-on operator work -- 1 left when its review chain stopped | §51                                       |  [/]   |
| ⭐  |  54   |   §54   | Review follow-up: The runner hands integration to the integrator -- 4 left when its review chain stopped                                   | §21                                       |  [/]   |
| ⭐  |  55   |   §55   | A waiting worker blocks on the bus instead of polling with model turns                                                                     | §21                                       |  [/]   |
| ⭐  |  56   |   §56   | Plan tracks are hand-written: a merge or a commit never loses their rows                                                                   | --                                        |  [ ]   |
| ⭐  |  57   |   §57   | Activate the integrator culprit judge replay (`anthropic/claude-opus-5-5` with the `integrator` key)                                       | §25                                       |  [/]   |
| ⭐  |  58   |   §58   | Review follow-up: Receipt binding and worker handoff: transcript, lock and manifest fixes -- 3 left at the review cap                      | §22                                       |  [/]   |
| ⭐  |  59   |   §59   | Review follow-up: Integration check scope: path equivalence, stalled checks and guest locks -- 3 left when its review chain stopped        | §38, §23                                  |  [ ]   |
| ⭐  |  60   |   §60   | Review follow-up: Shadow report: bounded line alignment -- 3 left when its review chain stopped                                            | §31                                       |  [/]   |
| ⭐  |  61   |   §61   | The lane system is removed: main builds everything                                                                                         | none                                      |  [ ]   |

Old TODO-08 numbers: §1 was §48, §2 was §49, §3 was §50, §4 was §51, §5 was §52, §6 was §53, §7 was §54, §8 was §55, §9 was §56, §10 was §57, §11 was §58, §12 was §59, §13 was §71, §14 was §74, §15 was §75, §16 was §79, §17 was §85, §18 was §91, §19 was §92, §20 was §93, §21 was §94, §22 was §97, §23 was §98.

## 1. Two engines, one gate set: the lane policy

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
> - Scope boundary: a pinned threat model for host-tooling reviews belongs to TODO-08 section 62.

> **Verified:** 2026-11-23 | commit `3b57a38b1` | 5/5 items | runner files 473 passed, gate set 250 passed, `scripts/overnight/tests/run-all.sh` 100 passed, 0 failed | ruff and shellcheck clean | `review_pin.py --check` ok | `site/build.py --check` ok | `test-ai-system.sh` 93 passed | lint 0 errors
> **Quality reviewed:** 2026-11-23 | Codex 202x (plan, round 67x, performance 67x, completion 67x) | every returned finding fixed with a regression that fails on the commit before it, 0 open | stamped at the pass cap on operator direction without clean performance and completion passes on `3b57a38b1` (the last wave's six findings were fixed in the same cycle and not re-reviewed; todo/answers.md Q51) | the open-ended failing-host scope that kept each wave finding new cases is owned by [TODO-08 section 62](TODO-08-automation-hardening.md#62-review-depth-per-path) (item: "Host-tooling paths carry a pinned threat model")

## 2. The lane map and the commit check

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

The commit gate's judgment of a lane's ship (its Astra receipt instead of Claude's session state) was split to [§13](#13-a-lanes-ship-is-judged-by-its-astra-receipt) on 2026-11-23 and superseded by [§14](#14-four-lane-antigravity-workflow-and-parallel-test-runner). -> XREF: 00-infrastructure/TODO-08-automation-hardening.md §14 (item: "Hook and commit-gate parity across `.claude/hooks/`, `.githooks/`, `scripts/review_pin.py`")

> **Notes:**
> - What shipped: `.conclave/lanes.toml` and `scripts/lanes.py` (its one reader), the commit check in pre-commit, commit-msg and prepare-commit-msg, triage's lane reservations, and a post-commit refresh rebuilt on one amend and one README writer.
> - Decisions: the check judges the index against HEAD (todo/answers.md Q59); post-commit amends only when git runs it, leaves a signed commit alone, and replaces a README checkout only when its bytes are the commit's (Q60).
> - Bounds on the map: 128 KiB, 500 characters a line, 240 characters and 16 directories an entry, 64 characters a lane name; `generated` lists files; entries that cannot exist together are refused.
> - Scope boundary: line tally is TODO-08 section 73, cap refusal is TODO-08 section 64, and the 4-lane Antigravity workflow is [§14](#14-four-lane-antigravity-workflow-and-parallel-test-runner) (superseding §3 to §12 and §13).

> **Verified:** 2026-11-24 | commit `899733481` | 5/5 items | `test_lanes.py`, `test_post_commit_amend_scope.py` and `test_no_verify_refused_by_git.py` 259 passed, `scripts/overnight/tests/run-all.sh` 102 passed, 0 failed | `test-ai-system.sh` 93 passed | lint 0 errors | a mutation control was run and failed in each of waves 42 to 53
> **Quality reviewed:** 2026-11-24 | Codex: plan 1, round 20, performance 54, completion 9, reconciliation 44 (128 checked passes, 73 past the cap of 55; one round was sent past it, todo/answers.md Q60) | the performance and reconciliation passes on `899733481` are both clean (HIGHEST none); the last round (`d2248fe21`) ended P1 and, past the cap, none was sent on the stamped candidate | the findings of waves 42 to 53 are fixed with regressions, the earlier waves as their commits record, 0 open on the candidate | the dispatcher refusing a round past the cap is [TODO-08 section 64](TODO-08-automation-hardening.md#64-re-dispatched-passes-name-the-repair)

## 3. Section claims on origin

> **Spawned-by:** root
> **User impact:** two lanes can start the same section and waste a section's work each.

- [/] Superseded by [§14](#14-four-lane-antigravity-workflow-and-parallel-test-runner): dynamic leases and task dispatch in `scripts/lane_bus.py` replaced origin ref claims.

> **Deferred:** Superseded by [§14](#14-four-lane-antigravity-workflow-and-parallel-test-runner): replaced by the direct 4-lane Antigravity orchestrator and lease bus. -> XREF: 00-infrastructure/TODO-08-automation-hardening.md §14 (item: "`scripts/lane_bus.py` provides the direct 4-lane bus")

## 4. One push queue for every lane

> **Spawned-by:** root
> **User impact:** two lanes pushing at once break the one-push-to-green rule and turn `main` red.

- [/] Superseded by [§14](#14-four-lane-antigravity-workflow-and-parallel-test-runner): workers run targeted checks and commit on lane branches, while `main` owns full validation, integration, and push over `scripts/lane_bus.py`.

> **Deferred:** Superseded by [§14](#14-four-lane-antigravity-workflow-and-parallel-test-runner): replaced by orchestrator-only integration, full validation, and push flow. -> XREF: 00-infrastructure/TODO-08-automation-hardening.md §14 (item: "`scripts/lane_bus.py` provides the direct 4-lane bus")

## 5. Extra lanes stay light

> **Spawned-by:** root
> **User impact:** three extra lanes running builds and QEMU at once starve the host and the run.

- [/] Superseded by [§14](#14-four-lane-antigravity-workflow-and-parallel-test-runner): full builds, full suites, and pushes stay on `main` while worker lanes run targeted checks and commit locally.

> **Deferred:** Superseded by [§14](#14-four-lane-antigravity-workflow-and-parallel-test-runner): replaced by orchestrator-only full validation and lightweight worker lanes. -> XREF: 00-infrastructure/TODO-08-automation-hardening.md §14 (item: "`scripts/lanes.py` and `.conclave/lanes.toml` support the 4-lane Antigravity topology")

## 6. The lane command and the userland lane

> **Spawned-by:** root
> **User impact:** the operator starts, watches and stops each lane on its own, whenever they want, and a lane that cannot start says why.

- [/] Superseded by [§14](#14-four-lane-antigravity-workflow-and-parallel-test-runner): `scripts/lane.sh` manages `main` and `lane-1` through `lane-3` independently on linked worktrees.

> **Deferred:** Superseded by [§14](#14-four-lane-antigravity-workflow-and-parallel-test-runner): replaced by `scripts/lane.sh` 4-lane Antigravity launcher. -> XREF: 00-infrastructure/TODO-08-automation-hardening.md §14 (item: "`scripts/lane.sh` and `scripts/lane-desktop.sh` manage `main` and `lane-1` through `lane-3`")

## 7. The run knows its lanes

> **Spawned-by:** root
> **User impact:** stopping main while lanes run would leave them without the heartbeat that watches them.

- [/] Superseded by [§14](#14-four-lane-antigravity-workflow-and-parallel-test-runner): `scripts/run.sh`, `scripts/lane.sh`, and `scripts/overnight/lane-heartbeat.sh` coordinate single-lane Claude and 4-lane Antigravity status.

> **Deferred:** Superseded by [§14](#14-four-lane-antigravity-workflow-and-parallel-test-runner): replaced by 4-lane orchestration and single-lane Claude parity. -> XREF: 00-infrastructure/TODO-08-automation-hardening.md §14 (item: "`scripts/lanes.py` and `.conclave/lanes.toml` support the 4-lane Antigravity topology")

## 8. The Neon driver and its task queue

> **Spawned-by:** root
> **User impact:** Neon is kept busy on what it does best (the 1M-token context, reading images and video) and its output is checked by scripts, never trusted on its word.

- [/] Superseded by [§14](#14-four-lane-antigravity-workflow-and-parallel-test-runner): interactive `agy` orchestrator and worker lanes using `scripts/lane_bus.py` replaced the headless Neon driver queue.

> **Deferred:** Superseded by [§14](#14-four-lane-antigravity-workflow-and-parallel-test-runner): replaced by the direct 4-lane Antigravity workflow. -> XREF: 00-infrastructure/TODO-08-automation-hardening.md §14 (item: "`scripts/lane_bus.py` provides the direct 4-lane bus")

## 9. No lane fault is silent

> **Spawned-by:** root
> **User impact:** a lane that dies or stalls must be seen by the operator, never discovered hours later.

- [/] Superseded by [§14](#14-four-lane-antigravity-workflow-and-parallel-test-runner): `scripts/overnight/lane-heartbeat.sh` and `scripts/lane_bus.py` track heartbeats, stale leases, and escalations.

> **Deferred:** Superseded by [§14](#14-four-lane-antigravity-workflow-and-parallel-test-runner): replaced by `scripts/overnight/lane-heartbeat.sh` and lane bus health tracking. -> XREF: 00-infrastructure/TODO-08-automation-hardening.md §14 (item: "`scripts/overnight/lane-heartbeat.sh` monitors live lanes, stale leases, and escalations")

## 10. Desktop shortcuts for the lanes

> **Spawned-by:** root
> **User impact:** the operator starts main first, then any lane from the desktop.

- [/] Superseded by [§14](#14-four-lane-antigravity-workflow-and-parallel-test-runner): `scripts/lane-desktop.sh` and `scripts/campaign-icon.py` create desktop launchers for all 4 Antigravity lanes.

> **Deferred:** Superseded by [§14](#14-four-lane-antigravity-workflow-and-parallel-test-runner): replaced by `scripts/lane-desktop.sh` 4-lane desktop launchers. -> XREF: 00-infrastructure/TODO-08-automation-hardening.md §14 (item: "`scripts/lane.sh` and `scripts/lane-desktop.sh` manage `main` and `lane-1` through `lane-3`")

## 11. Ready UI surfaces go to Neon

**Design:** n/a -- task routing and a done check; superseded by §14

> **Spawned-by:** root
> **User impact:** Neon builds a Windows 11 surface only when its capture is complete, so the 1:1 work is checked against the reference, not remembered.

- [/] Superseded by [§14](#14-four-lane-antigravity-workflow-and-parallel-test-runner): the `main` orchestrator dispatches work across `lane-1` through `lane-3` with dynamic directory leases.

> **Deferred:** Superseded by [§14](#14-four-lane-antigravity-workflow-and-parallel-test-runner): replaced by orchestrator-dispatched 4-lane routing. -> XREF: 00-infrastructure/TODO-08-automation-hardening.md §14 (item: "`scripts/lane_bus.py` provides the direct 4-lane bus")

## 12. Lanes pilot

> **Spawned-by:** root
> **User impact:** the lanes are proven by a real run before all four go live.

- [/] Superseded by [§14](#14-four-lane-antigravity-workflow-and-parallel-test-runner): the 4-lane Antigravity system replaces the 2+2 pilot.

> **Deferred:** Superseded by [§14](#14-four-lane-antigravity-workflow-and-parallel-test-runner): replaced by the 4-lane Antigravity rollout. -> XREF: 00-infrastructure/TODO-08-automation-hardening.md §14 (item: "`scripts/lane.sh` and `scripts/lane-desktop.sh` manage `main` and `lane-1` through `lane-3`")

## 13. A lane's ship is judged by its Astra receipt

> **Spawned-by:** section 2 (split)
> **User impact:** a Neon lane commits from a worktree with no Claude session, so a gate that reads Claude's skill progress and review state refuses every section it ships, or would pass one it cannot judge.

- [/] Superseded by [§14](#14-four-lane-antigravity-workflow-and-parallel-test-runner): `section_commit_gate.py` now judges both `claude` and `agy` section ships by Astra pass receipts.

> **Deferred:** Superseded by [§14](#14-four-lane-antigravity-workflow-and-parallel-test-runner): Astra-receipt commit gating for both engines landed in §14. -> XREF: 00-infrastructure/TODO-08-automation-hardening.md §14 (item: "Hook and commit-gate parity across `.claude/hooks/`, `.githooks/`, `scripts/review_pin.py`")

## 14. Four-lane Antigravity workflow and parallel test runner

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
> **Quality reviewed:** 2026-11-29 | Codex: plan 1, round 47, performance 8, completion 2, reconciliation 4 (62 passes; pass_cap 55 plus closing_cap 3, so the section closed at 58 by operator direction 2026-11-29) | findings through the eighth performance pass were fixed with a regression that fails on the commit before it | the last performance pass on `627538fea` returned HIGHEST P1 (`stop all` waits on the bus lock with no deadline) and two P2s; all three are filed, not fixed, in [§15](#15-single-transaction-lane-lifecycle-redesign)

> **XREF:** the findings left open when §14 reached its review limit are filed in [§15](#15-single-transaction-lane-lifecycle-redesign) (item: "`stop all` takes the bus lock with a deadline").

## 15. Single-transaction lane lifecycle redesign

> **Spawned-by:** section 14 (review)
> **User impact:** a suspended bus reader can hang `lane.sh stop all`, a stop can overrun its deadline, and every status or heartbeat cycle spends about 72 tmux calls.

§14 left the lane lifecycle as several lock scopes (main runner, lane, bus) taken in sequence. The three findings below are the open items of its performance pass on `627538fea`, filed here because §14 passed pass_cap+3 (operator direction 2026-11-29); the redesign takes each command's records and bus state in one bounded transaction. XREF: [§14](#14-four-lane-antigravity-workflow-and-parallel-test-runner).

- [x] Every lane command runs under one deadline: `lanes.py` `_set_deadline`/`_left` bound the bus lock, lane and runner locks, each tmux call and polling sleep; expiry refuses with exit 2 and gives nothing up
- [x] `stop all` takes the bus lock within its deadline: `bus_lock` raises `BusContention`, never read as a foreign owner (`ForeignBus`); the stop records every target before it waits
- [x] A batch stop ends by its deadline: TERM takes at most half the time left, KILL the rest, and `<kind>_term_sent` sends a later attempt straight to KILL
- [x] A stopped lane stays stopped: the journal keeps each lane's latest stop generation (a counter); `start all` reads it once, and a start admitted before a finished stop refuses
- [x] A stop killed at any step is finished unattended by its `lane finish-stop` owner or successor, chosen before and after publication
  - Limit: a stop suspended past every finisher's lifetime, then killed, waits for `bash scripts/lane.sh stop <lane>` (for a claude main, `stop orchestrator`; a status does not stop its runner), [§17](#17-the-lane-lifecycles-recurring-costs).
- [x] A claude main is acknowledged last: its request is taken out only once `run.sh stop` (bounded, process group killed on expiry) succeeded
- [x] Reconcile reads each tmux server once per command (`_INVENTORY`); a teardown lists afresh; the cost across ticks is [§17](#17-the-lane-lifecycles-recurring-costs)
- [x] Commit: `"lanes: bounded, crash-safe lane lifecycle"`

**Test checkpoint:** `test_lane_lifecycle.py`, `test_lane_writer_liveness.py` and `test_four_lanes.py` pass, each new regression failing on `627538fea`.

> **Test runner:** `python3 -m pytest scripts/overnight/tests/test_lane_lifecycle.py scripts/overnight/tests/test_lane_lifecycle_interrupts.py scripts/overnight/tests/test_lane_stop_recovery.py scripts/overnight/tests/test_four_lanes.py scripts/overnight/tests/test_lanes.py scripts/overnight/tests/test_lane_writer_liveness.py scripts/overnight/tests/test_lane_landing_bytes.py` (on the completion-pass candidate, 2026-11-30: 467 collected, 466 passed; the one failure was a fake tmux in `test_four_lanes.py` that did not answer as tmux does, fixed and passing)
> **Notes:**
> - What shipped: one deadline per lane command, `BusContention`/`ForeignBus`, a kept stop generation, the detached finisher, a KILL reserve and a per-command tmux inventory, in `scripts/lanes.py`; `run-common.sh` bounds `run.sh`'s tmux and lock waits by a passed deadline.
> - How it integrates: `lane_main` sets the deadline; `life_stop` chooses each target's finisher and publishes in one journal-lock hold (an owner, or one waiting successor that takes over when the owner retires on its bounded clock); a heartbeat tick that meets a pending stop starts the finisher instead of tearing down in its own session.
> - Review: the stop's recovery owner, the runner watchdog (it leads its session and kills it on expiry), three-way tmux and git answers (absent only when the tool says so) and bounded record reads came from ten rounds and two performance passes; rounds 4 to 10 kept reopening the finisher's expiry, so the handoff was replaced by the successor model.
> - Downstream effects: the stop journal is never deleted (its counter must not restart); the shape before the counter still reads.
> - Canonical doc: [the sessions page](../../docs/infrastructure/sessions.md).
> - Scope boundary: the runner's own start and boot recovery are [TODO-08 §82](TODO-08-automation-hardening.md#82-the-runners-start-and-boot-recovery-are-crash-safe); the lifecycle's recurring costs (tmux and `/proc` per tick, the bus mailbox query) are [§17](#17-the-lane-lifecycles-recurring-costs); seven plan passes grew this section past one review unit.
> **Verified:** 2026-11-30 | commit `f6dff1582` | 8/8 items (one with its stated limit) | lane and run suites on the completion-pass candidate: 467 collected, 466 passed, the failure a test fake fixed; every later fix with its regression in `test_lane_stop_recovery.py` (68 passed) and the runner-suite gate (113 passed)
> **Quality reviewed:** 2026-11-30 | Codex: plan 7, round 10, performance 2, completion 1, reconciliation 3 (23 passes: pass_cap 20 plus closing_cap 3) | every finding through the last reconciliation was fixed with a regression; rounds 4 to 10 reopened the finisher's expiry, so the handoff was replaced | open, filed in [§17](#17-the-lane-lifecycles-recurring-costs): the final closing pass's three P2s and the first performance pass's remaining findings

## 16. The Claude Orchestrator switch: the runner on main, three agy worker lanes

> **Spawned-by:** root (operator, 2026-11-28 decision; 2026-11-29 spec and ordering, todo/answers.md Q72)
> **User impact:** the four-lane system runs agy on every lane, so the integrator that merges, builds, boots and pushes is the engine with the weaker stop judgment, and the Claude runner can never use a worker.

The Claude runner (`scripts/run.sh`; Opus 5.5 at medium by the session model, never `--effort`) becomes the Orchestrator on `main`; lane-1 to lane-3 stay agy workers on their worktree branches ([the sessions page](../../docs/infrastructure/sessions.md)). The runner works alone exactly as today; workers are optional. It depends on [§15](#15-single-transaction-lane-lifecycle-redesign): its plan pass found that `run.sh stop` draining workers inherits §15's unbounded bus lock, a P1 hang even for a solo stop. The session builds and tests it; the operator starts the campaign.

- [x] Engine flip: `.conclave/lanes.toml` `[lane.main] engine = "claude"`; main starts, stops, restarts and attaches through `run.sh` via §14's reconcile, gaps filled there
- [/] The runner works alone: with no worker running `run.sh` is unchanged; workers refuse to start with no runner live and stop with it
  - Done 2026-11-30: workers refuse with no runner live, and `run.sh start` conflicts only with a four-lane writer for main. Open: `run.sh stop` does not yet stop the workers.
  - Test: a solo run completes a section the same as before this change.
- [/] At each section boundary (push green, next section not started) the runner integrates finished worker branches from `lane_bus`
  - Done 2026-11-30: the procedure is in the overnight-sequencer skill (Worker lanes). Open: the fixture campaign that integrates one handoff end to end.
  - It reads the full diff, refuses a branch whose Astra receipts are missing or not clean, merges, runs the full build and boot matrix, pushes once, and waits for green CI.
  - Replaced while the scripted integrator is live, and kept as the fallback: [§20](#20-the-scripted-integrators-shadow-cycle), [§24](#24-the-scripted-integrator-lands-live-batches) and [§21](#21-the-runner-hands-integration-to-the-integrator).
  - A worker whose findings repeat in code its own last fix added gets a redesign request through `lane_bus` instead of a merge.
  - Lock, liveness, signal, deadline, kernel and boot sections stay with the runner; bounded sections go to workers.
- [/] Desktop shortcuts match the operator's desktop: `run-desktop.sh` creates "Impossible OS Claude campaign", keeps Watch and Stop, and removes an old "Start run"
  - `lane-desktop.sh` creates no Orchestrator shortcut and keeps the three "Impossible OS Lane N Gemini campaign" shortcuts; `test_run_desktop_icons.py` and the lane-desktop check follow.
- [x] Doc sync: CLAUDE.md "Two engines, one gate set", `parallel-lanes.md` and `GEMINI.md` describe the runner as Orchestrator with optional agy workers
  - todo/answers.md gets the evidence (agy's section 14 waves 1 to 5 against Claude's rounds) and the reversal cost (`[lane.main] engine = "agy"`, re-run `lane-desktop.sh install`).

**Test checkpoint:** a solo `run.sh` section completes as before; a fixture campaign integrates one worker handoff and stops with no orphan process.

> **Deferred:** Removed with the lane system (operator 2026-12-16, Q160): main builds everything and the code these items name is gone; revivable from git history -> XREF: 00-infrastructure/TODO-11-lanes-and-integration.md §61 (item: "The lane code goes: `lanes.py`, `lane_bus.py`, `lane.sh`, `lane-desktop.sh`, `lane_registry.py`, `lane5/`, `mechanics/`, the lane map and registry, their hooks, tests, prompts and docs")

## 17. The lane lifecycle's recurring costs

> **Spawned-by:** section 15 (review)
> **User impact:** every heartbeat tick and `status all` repeats host-wide `/proc` scans and about 72 tmux calls for four lanes, a few waits still run past the command's deadline, and an idle tick materializes the whole bus mailbox; on a busy build host the lanes spend their tick budget on bookkeeping and can hold the bus lock while git or the mailbox is read.

Found by [§15](#15-single-transaction-lane-lifecycle-redesign)'s first performance pass (2026-11-30). §15 fixed its two P1s there (a suspended publisher kept a finisher alive; a FIFO in place of a record blocked every stop) and the unused tmux probes in `run.sh stop`; these are the rest, none a correctness defect of the lifecycle.

- [/] Four heartbeat ticks make at most one tmux listing per real server each
  - The server is identified once and names are filtered to the lane before tags are read; ownership is still verified per candidate. A test counts every tmux call across four ticks and a teardown.
- [/] Read-only inventory scans `/proc` once per command, indexed by lane and kind, the scan checks the deadline and an interrupted scan counts as incomplete; teardown keeps its fresh scans
- [/] `_await_tag` and `_tag_of` take only the time left, and `_tag_of` runs only where its result is used
- [/] The runner watchdog's cleanup time is reserved inside the caller's deadline, and the deadline reaches `run.sh` with subsecond precision
- [/] A finisher waits only for stops of its own lane, and its attempt budget is computed after that wait
- [/] `_bus_is_ours` resolves this checkout's git directory before taking the bus lock
- [/] The heartbeat asks the bus a bounded yes-or-no "work pending?" instead of `poll --json`
- [/] A finisher started by a publisher is handed its lock without an unlocked startup interval (no duplicate launches in a burst)
- [/] A stop published, then suspended past every finisher's lifetime and killed, is still finished unattended
  - Needs a trigger outside the finishers (the boot and start recovery of [TODO-08 §82](TODO-08-automation-hardening.md#82-the-runners-start-and-boot-recovery-are-crash-safe), or a pending-stop check in the runner's own heartbeat); today `bash scripts/lane.sh stop <lane>` finishes it (`stop orchestrator` for a claude main).
- [/] A stop's result reports the teardown it actually completed, never a request kept for a later one
  - Overlapping publications (generation 2 published before the first stop locks main) with the map unreadable must not exit 0; a claude main prints "stopped" only after its runner stop succeeded.
- [/] `run_load_identity` validates the file it reads: one no-follow, nonblocking open, `fstat` of that descriptor, at most 4097 bytes from it
- [/] Under host load the lane commands still finish: `test_lane_lifecycle_interrupts.py` passes with the host at twice its core count
  - 2026-12-08, load 11.8 on 6 cores: the suite failed twice (a writer left with no recorded pid after an interrupted start; a stop refused as "git rev-parse: this command's deadline passed before it could run"), then passed 3 of 3 with no change.
  - The fix sizes the commands' git deadlines for a loaded host, never the test's waits. A run of the suite beside a CPU-bound load is the regression.

**Test checkpoint:** each item has a regression that fails before it; `test_lane_lifecycle.py`, `test_lane_stop_recovery.py` and `test_four_lanes.py` pass.

> **Deferred:** Removed with the lane system (operator 2026-12-16, Q160): main builds everything and the code these items name is gone; revivable from git history -> XREF: 00-infrastructure/TODO-11-lanes-and-integration.md §61 (item: "The lane code goes: `lanes.py`, `lane_bus.py`, `lane.sh`, `lane-desktop.sh`, `lane_registry.py`, `lane5/`, `mechanics/`, the lane map and registry, their hooks, tests, prompts and docs")

## 18. Review receipts bind to the diff, and workers run the whole chain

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
- [x] Main stamps each handed-off section at its own integrated tip (design spec part 3 step 2; the orchestrator procedure); automating it is §20's
- [x] Commit: `"review: receipts bind to the diff, and workers run the whole chain"`

**Test checkpoint:** a reviewed range cherry-picked onto a newer base is covered; the same range with one hunk changed is not.

> **Test runner:** `python3 -m pytest -q scripts/overnight/tests/test_three_pass_gate.py scripts/overnight/tests/test_review_pin.py` and `bash scripts/overnight/tests/run-all.sh` (moved-range coverage, hunk and whitespace refusal, rebase carry, `integrate-import` once).

> **Notes:**
> - Shipped: `review_pin.transition`/`diff_id`/`same_transition`, `diff_id` on receipts, `_candidate_head` in the stamp gate, the whole chain at `handoff`, rebase carry, `integrate-import`.
> - Integration: a worker's chain travels on the handoff record and lands in main's manifest with `moved_from`/`moved_to`; the gate recomputes the change, never trusts the stored id.
> - Downstream: §20's integrator imports and stamps each section at its integrated tip; until it is live the runner runs `integrate-import` itself before stamping a handoff.
> - Canonical doc: [the scripted integrator design](../../docs/specs/2026-12-02-scripted-integrator-design.md) part 1; worker steps in `docs/infrastructure/lane-prompts/worker.md`.
> - Scope: a moved diff does not prove its interaction with code that landed after the worker's base; the integration build and tests own that.
> **Verified:** 2026-12-04 | commit `99bacc5c4` | 8/8 items | `test_four_lanes.py` (the seven lane-stop tests refuse inside the run by design), `test_launch_evidence.py` 109, `test_review_pin.py`, `test_three_pass_gate.py`, `test_review_spawn.py`, `test_lanes.py` 251 and `test_commit_gate_script_lines.py` pass; every fix since round 7 red-checked
> **Quality reviewed:** 2026-12-04 | Codex: plan 1, round 19, performance 2, completion 1 (23 passes: pass_cap 20 plus closing_cap 3) | every round and performance finding fixed with a regression; the failed-read and moved-checkout classes were closed by one mechanism each (strict git reads, `review_pin._located`) | open, filed in [§22](#22-receipt-binding-and-worker-handoff-transcript-lock-and-manifest-fixes): the completion pass's four P2, the performance pass on the final candidate, and a round over the unread fixes

-> XREF: [§16](#16-the-claude-orchestrator-switch-the-runner-on-main-three-agy-worker-lanes) (item: "At each section boundary (push green, next section not started) the runner integrates finished worker branches from `lane_bus`")

## 19. Integration checks follow the paths a batch touches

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
- [x] Completion: section 23 holds the cap's open findings; the tooling guide and the design describe the tiers
- [x] Completion: the review spawner aligns the tables it writes, so a filed row passes lint Check 17 as written

**Test checkpoint:** a `todo/`-only set is `docs`, a `scripts/` set is `tooling`, `src/apps/` is `product`, `src/kernel/smp/` is `boot`, and a mixed set takes the highest.

> **Test runner:** `python3 -m pytest -q scripts/overnight/tests/test_verify_tier.py` (66 collected, all run: the checkpoint sets, cumulative checks, every path `build.sh`, the Makefile and the smoke scripts name, the hook and step 16 on the shared list).

> **Notes:**
> - Shipped: `verify_tier.py` (`tier_of`, `classify`, `checks`, `--range`, `--run` stopping at the first failure); the post-commit smoke hook fires on `product` or `boot`; step 16 and the section manifest read `is_boot`.
> - Rule: a path a tier's check runs classifies at that tier or higher, so a change to a checker never skips its own check.
> - Downstream: [§20](#20-the-scripted-integrators-shadow-cycle) runs `verify_tier.py --run` over each batch.
> **Verified:** 2026-12-04 | commit `3484e487e` | 55/55 items | `test_verify_tier.py` 66, `test_receipts.py`, `test_review_spawn.py`, `test_format_md_tables.py` and the review-gate suites pass (607); a full suite and a smoke are VALID on the candidate's inputs; a docs-tier `verify_tier.py --run` passes lint, site and plan; every fix red-checked
> **Quality reviewed:** 2026-12-04 | Codex: plan 2, round 18, performance 1, completion 1 (22 passes; the reconciliation was refused, see §23) | every round, performance and completion P1/P2 fixed with a regression; the receipt flavor, the poll's guest liveness and the budgeted check group were each closed by one mechanism | open, filed in [§23](#23-integration-check-scope-path-equivalence-stalled-checks-and-guest-locks): three performance P2, three P3, the owed reconciliation, and the dirty-generated-files receipt gap

-> XREF: [TODO-08 §62](TODO-08-automation-hardening.md#62-review-depth-per-path) (item: "The deep set is every tier above `standard` in the pin's `[schedule.effort]`, never a second path list")

## 20. The scripted integrator's shadow cycle

> **Spawned-by:** root (operator, 2026-12-02; [the design](../../docs/specs/2026-12-02-scripted-integrator-design.md))
> **User impact:** every handoff waits for the runner's own section to finish; with helper lanes the queue would grow faster than one session can land it.

Split on 2026-12-04 (section manifest: 7 work items): this section builds the cycle and the shadow record that gates it; live landing is [section 24](#24-the-scripted-integrator-lands-live-batches) and the culprit judge and lane wiring are [section 25](#25-the-integrator-names-a-red-batchs-culprit-and-starts-with-the-lanes).

- [x] `scripts/overnight/integrate.py` runs one cycle in `../impossible-os-integrator`: up to six ready handoffs, picked oldest first, no model
  - Single instance (a lock in the lane bus directory); the worktree is reset to `origin/main` at the start of each cycle.
- [x] The batch runs its tier's checks; a red check is isolated by rebuilding the local candidate from halves, and only the failing handoff gets the failing verdict
- [x] Shadow mode picks, checks and records each handoff's verdict, never pushes and never changes lane-bus state; live mode is refused until the shadow record passes
  - The record compares each verdict with the runner's outcome once the handoff lands, is rejected or is reverted; it passes at ten compared handoffs with no disagreement other than a stricter verdict for a recorded reason.
  - No quality loss against the runner integrating by hand (operator, 2026-12-02); every disagreement is fixed first.
- [x] Commit: `"overnight: the scripted integrator's shadow cycle"`

**Test checkpoint:** on a fixture bus with three ready handoffs (one conflicting, one failing its tier, one clean) one shadow cycle records land, reject and fail for them, touches neither the bus nor the remote, and live mode is refused.

> **Test runner:** `python3 -m pytest -q scripts/overnight/tests/test_integrate.py` (the bwrap boundary tests run where `bwrap` can create a namespace), and `test_four_lanes.py -k straight_from_ready` for the rejection base; both run in `scripts/overnight/tests/run-all.sh`.

- [x] A shadow reset can overwrite another checkout’s staged work
  - P1, plan pass at `20b521f1e`, `todo/00-infrastructure/TODO-11-lanes-and-integration.md:455-456`
  - Recommendation: Clear Git repository, worktree, index and object-directory overrides before the first Git command and for verification children. Test with GIT_INDEX_FILE pointing at a fixture primary index containing staged-only changes and assert its bytes survive the cycle.
  - Fixed: `scrub_environment()` clears the Git overrides before the first Git command; `test_main_clears_an_inherited_index_and_hides_shadow_commits_from_hooks`.
- [x] Matching B does not match the candidate that earned a land verdict
  - P2, plan pass at `20b521f1e`, `todo/00-infrastructure/TODO-11-lanes-and-integration.md:458-460`
  - Recommendation: Count a positive observation only when its tested input and picked change match the runner’s evidence. For a batched handoff without that proof, verify B plus H alone or leave it uncounted. Add the dependency-plus-adapted-landing case to the report fixture.
  - Fixed: a batch land counts only when solo or the runner landed unadapted; `test_the_comparison_rules`.
- [x] A direct runner rejection can disappear from the pass decision
  - P2, plan pass at `20b521f1e`, `todo/00-infrastructure/TODO-11-lanes-and-integration.md:458-460`
  - Recommendation: Record the runner’s decision base on a direct rejection. Until comparable evidence exists, surface an observed land against that rejection as unresolved and prevent the report from passing. Test ten agreements plus one direct rejection.
  - Fixed: `integrate-reject` records `reject_main_sha`; a land against a rejection with no observation is unresolved and fails the report.
- [x] A rename can remove a boot input without selecting boot checks
  - P2, plan pass at `20b521f1e`, `todo/00-infrastructure/TODO-11-lanes-and-integration.md:457`
  - Recommendation: Use verify_tier.range_paths for every handoff and union its results for both tier selection and tooling scope. Test a cross-tier rename with rename detection enabled.
  - Fixed: tier and tooling scope come from the union of `verify_tier.range_paths` per handoff.
- [x] An unknown path can excuse an unrelated failure
  - P2, plan pass at `20b521f1e`, `todo/00-infrastructure/TODO-11-lanes-and-integration.md:459-460`
  - Recommendation: Require the recorded failing check to be one the unknown-path escalation actually added on this candidate. Test that an unknown path plus a lint failure against a clean runner landing remains a disagreement.
  - Fixed: unknown-path counts as stricter only when the failing check is one `escalation_labels()` added.
- [x] An inconclusive observation suppresses its own retry
  - P2, plan pass at `20b521f1e`, `todo/00-infrastructure/TODO-11-lanes-and-integration.md:455-459`
  - Recommendation: Suppress repeat picks only after a conclusive observation. Test two cycles on unchanged B with a timeout followed by success, and verify the report counts the handoff once.
  - Fixed: only conclusive observations (land, reject, fail) on B suppress a pick.

- [x] Candidate checks inherit the operator’s write access
  - P1, plan pass at `20b521f1e`, `todo/00-infrastructure/TODO-11-lanes-and-integration.md:465-467`
  - Recommendation: Run candidate-controlled commands inside an enforced isolation boundary. Give them a private writable checkout, Git metadata and scratch space. Keep the live bus, other checkouts, shadow ledger and push credentials outside their write authority. Verify this with a check that attempts to change a sentinel outside its checkout.
  - Fixed: checks run in bwrap with the bus, primary and lane checkouts read-only and credentials hidden; no bwrap means inconclusive; the boundary test writes a sentinel.
- [x] The first pick can be rescued by a later pick
  - P2, plan pass at `20b521f1e`, `todo/00-infrastructure/TODO-11-lanes-and-integration.md:468-470`
  - Recommendation: Bind the observation to the tree that actually passed and all handoffs in that tree. Require matching runner evidence for the base and change. If relying on solo proof, run B+H alone. Test a first pick repaired by the second pick with an adapted runner landing for the first.
  - Fixed: a failure is confirmed on B plus H alone, and a batch land against an adapted landing is uncounted.
- [x] A conflict with a predecessor becomes a permanent rejection on B
  - P2, plan pass at `20b521f1e`, `todo/00-infrastructure/TODO-11-lanes-and-integration.md:480-482`
  - Recommendation: Confirm a pick conflict on B+H alone before recording a conclusive rejection on B. If the solo pick succeeds, record the batch conflict as an interaction and keep H eligible. Cover the case where the runner lands H first.
  - Fixed: a batch conflict is retried on B plus H alone; a clean solo pick records an interaction and H stays eligible.
- [x] Inherited lint switches can silently weaken a green verdict
  - P2, plan pass at `20b521f1e`, `todo/00-infrastructure/TODO-11-lanes-and-integration.md:465-467`
  - Recommendation: Construct the verification environment from explicit supported inputs and apply only the skips selected by the tier plan. Test that a fixture with a known lint violation still fails when the parent exports the corresponding skip switch.
  - Fixed: checks run under `env -i` with an allowlist, so a parent skip switch never reaches them.

- [x] Candidate checks can persist changes in the operator’s home directory
  - P1, plan pass at `20b521f1e`, `todo/00-infrastructure/TODO-11-lanes-and-integration.md:484-486`
  - Recommendation: Start with a read-only host filesystem and a disposable HOME. Grant write access to the specific build, queue, cache and scratch locations the checks require. Include the fixture operator’s global Git configuration in the post-cycle byte comparison.
  - Rejected: outside the threat model (reviewed worker code making a mistake, not hostile code); todo/answers.md Q109.
- [x] A later check can verify different contents from the tree recorded as green
  - P2, plan pass at `20b521f1e`, `todo/00-infrastructure/TODO-11-lanes-and-integration.md:486-489`
  - Recommendation: Give each independent check a fresh view of the recorded candidate, with tracked inputs read-only and writable build outputs scoped to that check. Exercise a two-check fixture where the first changes an input that would make the second pass, and verify the original candidate receives no green observation.
  - Fixed: after every check a changed tracked or untracked file makes the candidate inconclusive (`tree_dirty`).

- [x] Tracked-only checks miss untracked sources compiled into the image
  - P2, plan pass at `20b521f1e`, `todo/answers.md:946`
  - Recommendation: Start each independent check with a fresh candidate source tree and private build outputs, or detect and remove every extra file the build can consume before the next check. Extend item j's regression with a tooling fixture that leaves an untracked kernel source supplying an otherwise unresolved symbol. The recorded candidate must earn no green observation.
  - Fixed: `tree_dirty` also reports untracked files, so a stray source left by a check makes the candidate inconclusive.

- [x] A check that starts Git with a clean environment regains the operator’s global configuration
  - P1, plan pass at `bba8df8aa`, `scripts/overnight/integrate.py:240-245`
  - Recommendation: Enforce the sanitized view at Git’s default global, XDG and system config paths inside the mount namespace. Extend the fixture test so a child with a fresh environment still sees no operator remote or authorization and can push to its own local fixture.
  - Fixed: the stripped global config is mounted over every default global and system config path; the boundary test runs a fresh-environment child.
- [x] Git in the primary or a sibling worktree still reads that worktree’s push settings
  - P1, plan pass at `bba8df8aa`, `scripts/overnight/integrate.py:235-239`
  - Recommendation: Give checks a sanitized view of worktree configuration wherever Git can discover operator checkout metadata. Verify remote and authorization lookup from the primary and a sibling with distinct worktree-specific settings, including a sibling registered after sandbox planning.
  - Fixed: the stripped repository config drops `extensions.worktreeConfig`, so no checkout's `config.worktree` is read; the boundary test reads it from the primary and a sibling.
- [x] A damaged observation can disappear before the pass decision
  - P2, plan pass at `bba8df8aa`, `scripts/overnight/integrate.py:560-586`
  - Recommendation: Treat every malformed newline-terminated record, including a blank one, as unreadable. Validate head and base against the repository’s full object-ID format before comparison. Add both cases to a ten-agreement fixture and assert that each blocks the report.
  - Fixed: a blank complete line is damaged, and head and base must be full object ids (`test_a_blank_complete_line_is_damaged_evidence`).

- [x] Candidate checks retain access to HTTPS credentials in ~/.netrc
  - P1, plan pass at `7e405a14e`, `scripts/overnight/integrate.py:246-257`
  - Recommendation: Mask ~/.netrc inside the candidate namespace. Extend the boundary test with a dummy netrc credential and verify that a sandboxed HTTPS fixture receives no operator authorization.
  - Fixed: `.netrc` and `_netrc` are masked with the other credential files; the boundary test reads a dummy netrc.
- [x] A damaged head ID can still remove a disagreement from the gate
  - P2, plan pass at `7e405a14e`, `scripts/overnight/integrate.py:628-631`
  - Recommendation: Validate object IDs against the bound repository's object format. For a known handoff ID, treat a recorded head that differs from the bus head as unresolved evidence that blocks the gate. Cover both the wrong-width and single-digit corruption cases in the ten-agreement fixture.
  - Fixed: a conclusive observation whose head differs from the bus head (a resubmission gets a new id) is unresolved and blocks the pass.

- [x] An earlier observation can hide a damaged head on the deciding base
  - P2, plan pass at `951b20e83`, `scripts/overnight/integrate.py:628-633`
  - Recommendation: Mark the handoff unresolved if any conclusive observation has a head different from the bus head. Extend the regression with a valid observation on an earlier base and a damaged one on the deciding base.
  - Fixed: any conclusive observation whose head is not the bus head makes the handoff unresolved.
- [x] A wrong-width base is accepted and removes a failure from comparison
  - P2, plan pass at `951b20e83`, `scripts/overnight/integrate.py:588-595`
  - Recommendation: Read the bound repository's object format once and require its exact width for both head and base. Test a wrong-width base on a failing observation against a runner landing and assert that it increments `unreadable` and blocks the pass.
  - Fixed: the report reads the repository's object format and requires that exact width for head and base.

- [x] Candidate Git retains configured SSH push credentials
  - P1, plan pass at `f5a2b5086`, `scripts/overnight/integrate.py:275-283`
  - Recommendation: Generate candidate Git configuration from the settings verification actually requires. Enforce the network push boundary independently of copied config while preserving local fixture pushes. Test with core.sshCommand selecting a fixture identity outside ~/.ssh and verify that a sandboxed push cannot update the fixture SSH remote.
  - Fixed: candidate git reads an allowlist of config keys (none names a transport, remote or credential), ssh and askpass are pinned to false in the sandbox, and signing is off; the boundary test proves no ssh starts.
- [x] A same-width base typo hides a real disagreement
  - P2, plan pass at `f5a2b5086`, `scripts/overnight/integrate.py:639-645`
  - Recommendation: Store and verify an integrity digest over each complete observation before using its fields for comparison. Treat records without verifiable integrity as unresolved or rebuild their evidence. Add the same-width single-digit mutation to the ten-agreement fixture and require it to block the pass.
  - Fixed: each observation carries a SHA-256 digest of its canonical JSON written by record(); a line whose digest does not match, a one-digit typo included, is damaged evidence.

- [x] The sandbox exposes Git’s default XDG credential store
  - P1, plan pass at `95d1d86f6`, `scripts/overnight/integrate.py:251-262`
  - Recommendation: Always mask $HOME/.config/git/credentials as well as any configured XDG credential path. Test with a dummy credential and XDG_CONFIG_HOME unset, including a fresh-environment child.
  - Fixed: `~/.config/git/credentials` is masked whether or not `XDG_CONFIG_HOME` is set; the boundary test reads it from a fresh-environment child.
- [x] Losing the final newline removes a sealed disagreement from the gate
  - P2, plan pass at `95d1d86f6`, `scripts/overnight/integrate.py:558-580`
  - Recommendation: Validate a nonempty final fragment before discarding it. Include an intact sealed observation in comparison and restore its delimiter under the writer lock before appending. Test that removing only the final newline blocks the report both before and after the next append.
  - Fixed: a sealed record that only lost its final newline is read as evidence, and the next append restores its newline instead of cutting it (`test_a_sealed_record_that_lost_its_newline_still_counts_and_is_kept`).

- [x] Losing two trailing bytes hides a recorded disagreement
  - P2, plan pass at `7f6707b6f`, `scripts/overnight/integrate.py:603-606`
  - Recommendation: Count a nonempty invalid tail as unresolved and preserve it across appends until its evidence is recovered. Add the two-byte truncation to the existing ten-agreement regression and verify the report stays blocked after another append.
  - Fixed: an unsealed tail counts as damaged and is kept, newline-terminated, across appends (fail closed, `todo/answers.md` Q109 addendum).
- [x] The report can combine ledger and bus snapshots that never agreed
  - P2, plan pass at `7f6707b6f`, `scripts/overnight/integrate.py:762-765`
  - Recommendation: Hold the integrator lock across the ledger read and the bus snapshot for both report and live eligibility, or return busy while a cycle holds it. Add a deterministic interleaving test that appends a disagreement between the two reads.
  - Fixed: the report and the live gate read the ledger and the bus together under the cycle lock, and return busy while a cycle holds it.

- [x] Losing a complete disagreement record makes the trial pass
  - P2, plan pass at `8f193326f`, `scripts/overnight/integrate.py:585-606`
  - Recommendation: Persist an independent checkpoint of the committed ledger length and digest under the cycle lock. Define crash recovery so a mismatch blocks the trial before another append can bless the shorter history. Extend the ten-agreement fixture with truncation exactly at the preceding newline.
  - Fixed by replacing the ledger: one JSON document with its record count and SHA-256, replaced whole by a synced rename; any mismatch blocks the record and refuses appends (`test_any_damage_to_the_ledger_blocks_the_pass_and_is_never_appended_to`, `test_a_crash_while_writing_the_ledger_leaves_the_last_whole_document`).
- [x] An ignored source can change the kernel that earns a green verdict
  - P2, plan pass at `8f193326f`, `scripts/overnight/integrate.py:355-362`
  - Recommendation: Verify build-discovered source inputs against the recorded candidate regardless of Git ignore rules, and remove stray inputs from the owned worktree before reuse. Add a regression where a tooling check leaves an ignored C file supplying an otherwise unresolved symbol and verify that neither the candidate nor the base run can use it as evidence.
  - Fixed: each candidate starts from a tree cleaned of ignored files, and an ignored file left outside the top-level `build/` and Python caches makes the candidate inconclusive (`test_a_check_that_changes_the_candidate_makes_it_inconclusive[ignored-source]`).
- [x] Redesign (2026-12-05, after seven redesign plan passes and a watcher steer): the sandbox empties HOME and the config home and adds back only `HOME_KEEP`; the ledger is one sealed document replaced whole
  - Replaces named credential masks and the appended line ledger; a class that reopens goes to a `Spawned-by` follow-up (`todo/answers.md` Q109).

- [x] A checkout directly under HOME exposes the real HOME to checks
  - P1, plan pass at `c2f341e7f`, `scripts/overnight/integrate.py:234-251`
  - Recommendation: Apply broad protection mounts before masking HOME, then restore only the individual checkout and tool paths that checks need. Add a fixture with the primary checkout directly under HOME and verify a credential sentinel stays unreadable.
  - Fixed: HOME itself is never bound back; only paths strictly under it are (`test_a_checkout_directly_under_home_leaves_home_masked`).
- [x] A missing ledger silently starts a new passing history
  - P2, plan pass at `c2f341e7f`, `scripts/overnight/integrate.py:595-600`
  - Recommendation: Distinguish first use from loss of an initialized ledger with durable initialization state. Detect the legacy ledger and migrate validated evidence or refuse to start a new history. Test upgrade and deletion after a recorded disagreement.
  - Fixed: a missing document after the first record, or beside the old line ledger, is unreadable and refuses appends (`test_a_ledger_that_goes_missing_after_its_first_record_is_not_a_new_history`).
- [x] The Python cache exemption admits untracked kernel sources
  - P2, plan pass at `c2f341e7f`, `scripts/overnight/integrate.py:357-365`
  - Recommendation: Check build-discovered source inputs against the candidate tree regardless of cache-directory names. Extend the ignored-source regression with a C file under `src/kernel/__pycache__/` and require an inconclusive verdict.
  - Fixed: only the top-level `build/` and tool caches are expected outputs, and Python writes no bytecode in the sandbox (`test_a_check_that_changes_the_candidate_makes_it_inconclusive[cache-source]`).
- [x] Performance pass at `959ad7585` (one P1, seven P2), all fixed
  - P1: the bus owner file is read through `lanes._read_record`, so a FIFO cannot hold the bus lock (`test_a_fifo_owner_file_is_refused_without_holding_the_bus_lock`).
  - Check outputs go to the sandbox's `check-output` through `RUN_ARTIFACT_ROOT`, so lint no longer dirties the candidate (`test_the_real_check_wrapper_leaves_the_candidate_tree_clean`).
  - One budget covers assembly, every leg and the last tree inspection (`test_a_spent_budget_starts_no_check`, `test_a_budget_spent_in_the_final_tree_inspection_is_not_green`).
  - A singleton failure reuses its own run and the first check uses the assembled batch (`test_a_singleton_failure_reuses_its_own_run_and_checks_only_the_base_again`, `test_a_clean_batch_is_picked_once`).
  - Base runs are keyed by the inputs the check reads (`test_base_runs_are_shared_unless_the_check_reads_the_paths`).
  - The ledger is read once per cycle and a damaged one refuses before any check (`test_a_damaged_ledger_refuses_the_cycle_before_any_check`); the report groups observations by handoff in one pass.
- [x] Performance re-run at `0d712160d` (three P2 in the fix range), all fixed
  - A failed check's failure ledger is stored under `RUN_ARTIFACT_ROOT` (`test_a_failing_check_keeps_its_failure_ledger_outside_the_candidate`).
  - The payload never inherits the output override, so a nested wrapper writes beside its own tree (`test_a_wrapper_inside_the_check_writes_beside_its_own_tree`).
  - The first candidate's budget starts before its assembly (`test_a_slow_first_assembly_spends_the_candidate_budget`).
- [x] Third performance pass at `3d05f306a` (one P1, one P2, both the budget class), replaced by one clock
  - Every git call of a candidate (reset, pick, range diff, manifest read, tree scan) runs under `candidate_clock` and gets only the time left (`test_no_git_call_starts_past_the_candidate_clock`).
  - A timeout in the first assembly or a solo conflict probe is inconclusive and the checkout is reset (`test_a_git_timeout_in_the_first_assembly_is_inconclusive_and_resets`, `test_a_conflict_probe_that_times_out_is_inconclusive_for_that_handoff`).
- [x] Fourth performance pass at `bcc9f5945` (one P1, two P2), all fixed
  - The reset clears an `index.lock` or `HEAD.lock` a killed git call left, since the cycle owns the worktree and holds the single-instance lock (`test_a_lock_left_by_a_killed_git_call_does_not_stop_the_next_cycle`).
  - The ownership check reads the common dir through the clocked `git()` (`test_the_ownership_check_reads_the_common_dir_through_the_clock`), and a range diff keeps its 60-second cap (`test_a_range_diff_keeps_its_own_short_limit`).
- [x] Fifth performance pass at `4958c5f89` (one P1, one P2), both fixed
  - Every git call runs in its own process group, ended whole on timeout, so no child of a timed-out call is still writing when the reset clears its lock (`test_a_git_timeout_ends_the_children_git_started`).
  - The common-dir lookup keeps the lane module's 10-second cap under the clock (`test_the_common_dir_lookup_keeps_its_short_limit`).
- [x] Closing performance pass at `966186978` (one P1), fixed for an interrupt after git starts
  - Ctrl-C or SIGTERM ends and reaps the running git group before the cycle lock is released (`test_an_interrupted_git_call_ends_its_group_before_unwinding`, `test_a_sigterm_unwinds_and_ends_the_running_git_group`).
  - The reconciliation at `fa8d0f6bb` found a cancellation during git startup still escapes; it is open in [§26](#26-shadow-cycle-git-config-isolation-and-rollback-reporting).

- [x] [plan-delivery] A FIFO in place of the ledger hangs the integrator
  - P1, completion pass at `8750e79f9`, `scripts/overnight/integrate.py:693-698`
  - Recommendation: Open the ledger nonblocking, verify with `fstat` that the opened descriptor is a regular file, and classify other file types as unreadable. Add a bounded FIFO regression that also verifies the cycle lock is released.
  - Fixed: the ledger is opened non-blocking and must be a regular file, else it is unreadable (`test_a_fifo_in_place_of_the_ledger_is_unreadable_and_frees_the_lock`).
- [x] [plan-delivery] A post-landing revert still counts toward the ten agreements
  - P2, completion pass at `8750e79f9`, `scripts/overnight/integrate.py:782-790`
  - Recommendation: Feed post-landing revert evidence into the report, using the recorded integration commits and a pinned main tip or a durable runner outcome. Test nine agreements plus one landed-then-reverted handoff and require the report to fail.
  - Fixed in part: a landing whose integration commits a `git revert` on the fetched main undoes counts as rolled back (the reconciliation's open rollback findings are in [§26](#26-shadow-cycle-git-config-isolation-and-rollback-reporting)), and no fetched main makes the record unreadable (`test_a_landing_reverted_on_main_fails_the_record`, `test_reverts_are_read_from_the_fetched_main`).
- [x] [plan-delivery] The three-handoff checkpoint bypasses the bus it claims to exercise
  - P3, completion pass at `8750e79f9`, `scripts/overnight/tests/test_integrate.py:128-138`
  - Recommendation: Store the three ready handoffs and one non-ready control on the fixture bus, invoke the `cycle` entry point, and assert the emitted verdicts, unchanged bus records and unchanged remote tip. Keep the deterministic check runner for this test.
  - Fixed: the checkpoint runs the `cycle` entry point over three ready handoffs and a landed control on the fixture bus (`test_the_cli_cycle_reads_the_bus_and_leaves_it_and_the_remote_alone`).
- [x] [record] The section records 19 tests, but the candidate collects 74
  - P3, completion pass at `8750e79f9`, `todo/00-infrastructure/TODO-11-lanes-and-integration.md:466`
  - Recommendation: Correct the count to 74 for this revision, or omit the count and retain the runnable command and conditional bwrap coverage.
  - Fixed: the test-runner note names the command and drops the count.

> **Notes:**
> - Shipped: `scripts/overnight/integrate.py` runs a shadow cycle over ready handoffs in a sandboxed worktree, records land, reject and fail verdicts in an all-or-nothing ledger, and compares them with what the runner did; it never writes the bus or pushes.
> - Rule: one candidate clock bounds every git call and check of a candidate; a git call runs in its own process group, which is ended on a timeout, an interrupt or SIGTERM.
> - Downstream: [§24](#24-the-scripted-integrator-lands-live-batches) lands live batches once the record passes; [§26](#26-shadow-cycle-git-config-isolation-and-rollback-reporting) holds the closing passes' open findings.

> **Verified:** 2026-12-05 | commit `fa8d0f6bb` | 46/46 items | `test_integrate.py`, `test_verify_tier.py` and `test_artifact_robustness.py` 154 passed | `scripts/overnight/tests/run-all.sh` 119 of 122 files ok: two failed on a TODO cache the run itself staled and pass on a rebuilt one, and `test_one_session_run.py` failed because the suite passed the live run's `RUN_MAIN_LOCK` into its fixtures; the suite's env scrub now drops it (`test_session_env_scrub.py`), and the file passes three runs in three | ruff clean | every fix mutation-checked red
> **Quality reviewed:** 2026-12-05 | Codex manifest receipts: plan 26, round 8, performance 12, completion 4, reconciliation 2; round cap 20 reached, closing passes: performance at `966186978`, completion at `8750e79f9`, reconciliation at `fa8d0f6bb` | every round, performance and completion P1/P2 fixed with a regression | the reconciliation at `fa8d0f6bb` ended P1 and its five findings (git-startup cancellation, four rollback-record gaps) are open in [§26](#26-shadow-cycle-git-config-isolation-and-rollback-reporting)

## 21. The runner hands integration to the integrator

> **Spawned-by:** root (operator, 2026-12-02; [the design](../../docs/specs/2026-12-02-scripted-integrator-design.md))
> **User impact:** with the integrator live, the runner must neither integrate the same handoffs nor push into the integrator's pre-push window.

- [x] One admission rule, `admits_new_batch()`: the shadow record passes and no `hold.json`; `build`, `land`'s new batch and `_rebuild`'s reselection all ask it
  - A rebuild the rule refuses still finishes its requeues and retires its journal, then builds nothing.
  - A journal held for a person always has `hold.json` (`land` writes it again when lost), so the one file is the test.
  - `build` uses one answer for the lease and the build; `land` advances a journal it owns with no shadow scan and asks the rule only when it may select a batch.
- [x] `build` and `land` hold `live.json` (pid, start time, wall time) under the single-instance lock while the rule admits; on exit it is rewritten only after a successful call
  - A refusal, a failure or a hold this call created removes it, so the runner can take the handoffs at once; recovery needs no lease.
- [x] `lanes.integrator_live()` reads it bounded: live while its owner process runs, else for 900 seconds after its last write
- [x] While the integrator is live, `lane_bus.py integrate-begin` without `--tree` refuses an ordinary `ready` handoff; `route: main` handoffs and ones the runner already holds stay with the runner
  - The integrator routes to main a handoff whose chain does not transfer; the runner integrates and reviews it on main even while the integrator is live.
- [x] The sequencer skill's worker-lanes step integrates what the bus lets it take, and says why the rest is left
- [x] A main `claim-section` refuses a section whose handoff landed in a commit the claimer's HEAD does not contain; the skill fast-forwards main before triage at each boundary
- [x] A main `claim-section` counts the paths of a claim an integrator attempt holds (owner `main`, `attempt_tree` set) as another reservation
- [x] The runner's ship step takes the bus push lock before its final rebase and holds it through the push: `integrate.py push-lock -- sh -c '<rebase, then push>'`
  - `push-lock` runs before the integrator's environment scrub, so the hook sees the runner, and its command inherits the locked descriptor, so a killed wrapper leaves the push locked.
  - The command runs lock-bound under an embedded Python supervisor (`_LOCK_SUPERVISOR` in `scripts/overnight/integrate.py`) that leads the process group, inherits the locked descriptor, kills the whole group on deadline expiry (mapped to exit 124), signal, or early child exit so no grandchild keeps the lock, even with the wrapper killed; the integrator's own push runs the same way.
- [x] `ci-wait.py` watches HEAD once it is pushed, an ancestor of `origin/main`, so a later integrator push does not hide the runner's CI verdict
  - One clock, started before the first git call, bounds every git and gh call by `--max`; a spent clock reports 124, never "not pushed".
- [x] `todo-graph.yml`'s validation and identity jobs take per-commit concurrency groups on pushes, as `build.yml` does, so a later push never cancels or replaces an earlier one's run
  - The identity gate's range starts at the last commit it passed, so parallel runs overlap and never drop a range.
- [x] `CLAUDE.md`, the parallel-lanes guide and `todo/answers.md` Q83 say the runner pushes once per section and the integrator once per batch, each watched to green
- [x] Commit: `"run: the runner hands integration to the integrator"`

**Test checkpoint:** with a fake live integrator and two ready handoffs, one ordinary and one routed to main, the sequencer's integration step takes only the routed one and leaves the other for the integrator, and a runner push waits while the integrator holds the lock.

> **Test runner:** `python3 -m pytest -q scripts/overnight/tests/test_integrate_land.py scripts/overnight/tests/test_lane_bus_integrator.py scripts/overnight/tests/test_lanes.py scripts/overnight/tests/test_ci_wait.py scripts/overnight/tests/test_integrate_live.py` (572 passed, 2026-12-09), through the lane test harness's environment (`run_all._scrub_env()`).

- [x] A live landing can build and push without publishing liveness
  - P2, plan pass at `7ce304048`, `todo/00-infrastructure/TODO-11-lanes-and-integration.md:671-672`
  - Recommendation: Publish liveness at the shared admission point reached by both `build` and `land` after the shadow record passes. Exercise the real `land` entry point from an absent marker and verify that a concurrent runner cannot claim an ordinary ready handoff.
  - Answered in the plan (second revision): one admission point after the record passes, reached by both `build` and `land`.
- [x] A healthy integrator loses ownership after 15 minutes
  - P2, plan pass at `7ce304048`, `todo/00-infrastructure/TODO-11-lanes-and-integration.md:671-672`
  - Recommendation: Keep the live lease valid throughout active live work, including long checks and landing, with bounded expiry after owner loss. Advance a fake clock beyond 900 seconds during a running check and verify that an ordinary claim is still refused, then verify fallback after the owner stops.
  - Answered in the plan (second revision): live while the owner process runs; the 900 seconds start only once it has exited.
- [x] An integrator push can invalidate the runner’s rebase while it waits for the lock
  - P2, plan pass at `7ce304048`, `todo/00-infrastructure/TODO-11-lanes-and-integration.md:675`
  - Recommendation: Acquire the shared lock before the runner’s final pull/rebase and hold it through the push. Preserve the existing stop on rebase failure. In the contention test, have the integrator advance the fixture remote before releasing the lock and assert that the runner subsequently publishes a descendant.
  - Answered in the plan (second revision): the lock is taken before the final rebase and held through the push.

- [x] A resumed landing can rebuild without publishing liveness
  - P2, plan pass at `7ce304048`, `todo/00-infrastructure/TODO-11-lanes-and-integration.md:671-673`
  - Recommendation: Publish the current owner under the single-instance lock before advancing an admitted journal. Keep the shadow check for new batches. Define one expiry rule and test a long build followed by a separate `land` process that requeues during recovery.
  - Answered in the plan (third revision): `build` and `land` publish under the single-instance lock before any work, resumed journals included.
- [x] The runner can miss red CI after the integrator advances main
  - P2, plan pass at `7ce304048`, `todo/00-infrastructure/TODO-11-lanes-and-integration.md:677`
  - Recommendation: Capture the successfully pushed SHA inside the lock and watch CI for that SHA across all wait retries. Test a runner push followed by an integrator push and a red result for the runner's SHA.
  - Answered in the plan (third revision): `ci-wait.py` watches a HEAD that is an ancestor of `origin/main`.
- [x] The push wrapper strips the runner identity used by pre-push
  - P2, plan pass at `7ce304048`, `todo/00-infrastructure/TODO-11-lanes-and-integration.md:676`
  - Recommendation: Dispatch the lock-only command before integrator environment scrubbing so its child receives the runner's original environment. Verify the unattended identity reaches the real pre-push hook.
  - Answered in the plan (third revision): `push-lock` is dispatched before the environment scrub.
- [x] Killing the lock wrapper can leave its push running unlocked
  - P2, plan pass at `7ce304048`, `todo/00-infrastructure/TODO-11-lanes-and-integration.md:676`
  - Recommendation: Make the process executing the ship command retain the locked descriptor through push completion. Preserve the skill's background invocation and test killing the wrapper during a blocked push while a second process attempts to acquire the lock.
  - Answered in the plan (third revision): the command inherits the locked descriptor.

- [x] A refused batch renews the lease that blocks runner fallback
  - P2, plan pass at `7ce304048`, `todo/00-infrastructure/TODO-11-lanes-and-integration.md:671-673`
  - Recommendation: Cover journal recovery with active-owner liveness, but end the lease immediately when admission refuses a new batch and no recoverable work remains. Test repeated refused `land` calls with an ordinary ready handoff and verify the runner can claim it after refusal.
  - Answered in the plan (fourth revision): only admitted work publishes; a refusal with nothing to recover removes the marker.
- [x] The runner can select a section the integrator already landed
  - P2, plan pass at `7ce304048`, `todo/00-infrastructure/TODO-11-lanes-and-integration.md:675-676`
  - Recommendation: Make selection and claim account for landings newer than the runner's checkout. Refresh the clean checkout before triage and revalidate a selected section if its landing completed between refresh and claim. Test that ordering with separate runner and integrator worktrees.
  - Answered in the plan (fourth revision): the main claim refuses a landed section its HEAD lacks; the skill fast-forwards before triage.

- [x] Polling a held member can indefinitely suppress runner fallback
  - P2, plan pass at `7ce304048`, `todo/00-infrastructure/TODO-11-lanes-and-integration.md:671-674`
  - Recommendation: After recovery, decide separately whether the integrator can take ordinary ready work. Clear the lease on exit when new batches are refused, while preserving ownership of the held member. Test two consecutive polls with a persistent mixed member, a failing shadow record and an unrelated ready handoff.
  - Answered in the plan (fifth revision): the lease follows the shadow record alone; recovery publishes nothing.
- [x] A later push can cancel the runner’s watched CI job
  - P2, plan pass at `7ce304048`, `todo/00-infrastructure/TODO-11-lanes-and-integration.md:680-681`
  - Recommendation: Give the validation job a per-SHA concurrency group for pushes to main, or make the runner retry a cancelled workflow on its pushed SHA and record an unresolved outcome if retries are exhausted. Verify the case where the second push arrives before the first validation finishes.
  - Answered in the plan (fifth revision): the validation job's concurrency group is per commit on pushes.

- [x] A held journal can block ordinary handoffs indefinitely
  - P1, plan pass at `7ce304048`, `todo/00-infrastructure/TODO-11-lanes-and-integration.md:671-674`
  - Recommendation: Treat a journal held for a person or an outstanding hold.json as closed admission. Clear the marker on that path, including when the current call creates the hold. Test repeated land polls with a passing shadow record, a held journal and an unrelated ready handoff that the runner must be able to take.
  - Answered in the plan (sixth revision): a hold closes admission, and the lease follows admission.
- [x] Recovery can rebuild and push after the shadow record fails
  - P2, plan pass at `7ce304048`, `todo/00-infrastructure/TODO-11-lanes-and-integration.md:671-672`
  - Recommendation: Finish the old journal's requeues and retirement unconditionally. Apply the shared admission decision before reacquiring any ready members for a rebuild. Test a moved main and a failing record, and verify that the members remain claimable and no replacement candidate is pushed.
  - Answered in the plan (sixth revision): `_rebuild` asks the admission rule before it reselects.
- [x] The identity job can still cancel a pending runner verdict
  - P2, plan pass at `7ce304048`, `todo/00-infrastructure/TODO-11-lanes-and-integration.md:680-682`
  - Recommendation: Preserve identity-gate's range coverage and specify how each pushed SHA obtains a verdict, either by preventing pending-job replacement or by retrying the cancelled workflow on its original SHA. Verify three qualifying pushes with the first identity job running and the second pending.
  - Answered in the plan (sixth revision): both jobs take per-commit groups on pushes.

- [x] Repeated build refusals can renew the lease indefinitely
  - P1, plan pass at `7ce304048`, `todo/00-infrastructure/TODO-11-lanes-and-integration.md:673-676`
  - Recommendation: Clear the lease when a call fails before it can take ready work. Renew the exit grace period only after a successful poll. Test two consecutive `land` refusals with `bwrap` unavailable and verify that the runner can take the handoff after each refusal.
  - Fixed in the implementation: a call that raises removes the lease; `test_a_land_that_fails_before_taking_work_leaves_no_lease`.
- [x] Main can reserve another section's paths during an integrator attempt
  - P2, plan pass at `7ce304048`, `todo/00-infrastructure/TODO-11-lanes-and-integration.md:679`
  - Recommendation: When evaluating a main claim under the bus lock, include leased paths from active handoffs whose `attempt_tree` belongs to the integrator. Test a main claim for a different section sharing one dynamic path after `integrate-begin --tree` and before landing. Verify that the claim succeeds after the reservation is released.
  - Fixed in the implementation: `_other_reserved_paths` counts them; `test_a_main_claim_counts_the_paths_an_integrator_attempt_holds`.

- [x] The runner-suite entry point crashed on the new ci-wait test
  - P1, round at `6dde2d8d0`, `scripts/overnight/tests/test_ci_wait.py:123`
  - Fixed: the file's entry point runs pytest; run-all 126 passed.
- [x] A killed push-lock wrapper removed the only push deadline
  - P1, round at `6dde2d8d0`, `scripts/overnight/integrate.py:3387`
  - Fixed: the command runs lock-bound under the embedded Python supervisor (`_LOCK_SUPERVISOR` inheriting the lock descriptor, killing the process group on deadline/signal/early exit and mapping deadline expiry to exit 124); `test_a_killed_push_lock_wrapper_still_frees_the_lock_at_the_deadline`.
- [x] Polling an owned journal renewed the lease forever
  - P1, round at `6dde2d8d0`, `scripts/overnight/integrate.py:341`
  - Fixed: a recovery-only call never rewrites the lease; `test_land_advances_an_owned_journal_without_the_shadow_scan`.
- [x] A killed integrator could leave its push running unlocked
  - P2, round at `6dde2d8d0`, `scripts/overnight/integrate.py:2499`
  - Fixed: its git push inherits the lock and runs lock-bound; `test_a_locked_git_keeps_the_lock_after_its_caller_dies_until_its_deadline`.
- [x] A rebuild reused the admission taken before main moved
  - P2, round at `6dde2d8d0`, `scripts/overnight/integrate.py:3524`
  - Fixed: each selection judges afresh; `test_land_judges_admission_afresh_at_each_selection`.
- [x] A ci-wait poll could exceed --max and return 3
  - P2, round at `6dde2d8d0`, `scripts/overnight/ci-wait.py:118`
  - Fixed: no floor above the clock, a spent clock is 124; `test_a_query_that_spends_the_clock_returns_124_on_either_workflow`.
- [x] An unreadable ancestry was reported as not pushed
  - P2, round at `6dde2d8d0`, `scripts/overnight/ci-wait.py:89`
  - Fixed: only a completed merge-base answer is "not pushed"; `test_an_ancestry_that_could_not_be_read_is_not_reported_as_not_pushed`.
- [x] The orchestrator prompt pushed outside the push lock
  - P2, round at `6dde2d8d0`, `docs/infrastructure/lane-prompts/orchestrator.md:40`
  - Fixed: the prompt names the locked rebase-and-push and the two pushers.
- [x] claim-next main skipped both main-claim checks
  - P2, round at `6dde2d8d0`, `scripts/lane_bus.py:1622`
  - Fixed: shared with claim-section; `test_main_claim_next_counts_the_paths_an_integrator_attempt_holds`, `test_main_claim_next_skips_a_section_landed_past_its_checkout`.
- [x] release main tripped over integrator-held claims
  - P2, round at `6dde2d8d0`, `scripts/lane_bus.py:5542`
  - Fixed: they are kept, --force included; `test_releasing_main_keeps_the_claim_an_integrator_attempt_holds`.
- [x] With no worker running the runner never fast-forwarded main
  - P2, round at `6dde2d8d0`, `SKILL.md:504`
  - Fixed: TRIAGE fast-forwards always; the claim rule covers a live integrator.
- [x] A TERM-ignoring descendant outlived the push deadline holding the lock
  - P1, round at `2c02706c2`, `scripts/overnight/integrate.py:176`
  - Fixed: the bound sends KILL to the whole group (measured: TERM left the grandchild alive); the wrapper-death test's grandchild ignores TERM.
- [x] A recovery push could race a section main did not claim
  - P2, round at `2c02706c2`, `SKILL.md:322`
  - Fixed: main claims every section before its first edit, whatever is running.
- [x] A stamp that rewrote a plan track was rejected
  - P2, round at `2c02706c2`, `scripts/overnight/integrate.py:1975`
  - Fixed: stamp and rollback cover the plan and every track the tree holds; `test_a_stamp_may_rewrite_a_plan_track_the_tree_holds`, `test_a_rollback_restores_a_plan_track_with_the_plan`.
- [x] An unreadable ancestry made the sequencer abandon CI
  - P2, round at `2c02706c2`, `scripts/overnight/ci-wait.py:205`
  - Fixed: it retries within the call, then 124; 3 only after 45 minutes; `test_a_fetch_that_recovers_within_the_call_reaches_the_verdict`.
- [x] A backward clock step stretched a dead integrator's lease
  - P2, round at `2c02706c2`, `scripts/lanes.py:293`
  - Fixed: the grace runs on the boot's elapsed clock; `test_the_integrator_grace_runs_on_the_boot_clock_whatever_the_wall_clock_does`.
- [x] A start time that could not be saved removed the wait's bound
  - P1, round at `53fce663a`, `scripts/overnight/ci-wait.py:206`
  - Fixed: an unsaved start is None and the call says so (3); `test_a_wait_whose_start_cannot_be_kept_is_no_verdict`.
- [x] One failed remote-tip lookup abandoned the verdict
  - P2, round at `53fce663a`, `scripts/overnight/ci-wait.py:194`
  - Fixed: tip, fetch and ancestry are asked again together; `test_a_failed_ls_remote_that_recovers_reaches_the_verdict`.
- [x] A brief ancestry failure ended a watch older than 45 minutes
  - P2, round at `53fce663a`, `scripts/overnight/ci-wait.py:205`
  - Fixed: the bound is the whole wait's 3 hours; `test_one_failed_fetch_after_45_minutes_of_watching_is_asked_again`.
- [x] Stopping the last worker stranded handoffs routed to main
  - P2, round at `53fce663a`, `SKILL.md:505`
  - Fixed: the boundary poll runs whether or not a worker is live.
- [x] A removed plan track blocked the rollback of a red batch
  - P2, round at `53fce663a`, `scripts/overnight/integrate.py:3174`
  - Fixed: tracks are generated paths beside the plan; `test_a_rollback_survives_a_track_the_runner_removed_after_the_batch`.
- [x] A repeated pid and start tick on a later boot kept the lease live
  - P2, round at `53fce663a`, `scripts/lanes.py:311`
  - Fixed: another boot's lease is refused first; the boot-clock test repeats both.
- [x] Finish the review: a round on the fix range from `53fce663a`, then the performance and completion passes, then stamp
  - Resumed and completed 2026-12-13: Astra round chain (spiral-detector filed follow-up section 54, also implemented in `6d0f9c500`), performance pass (`b170ccedb`), completion pass (`5cf0308ef`), and reconciliation passes (`35edea516`, `79d137659`, `d5f560156`, `b563d38d7` -> `SCOPED-HIGHEST: P3`).

- [x] [plan-delivery] Adjacent generated row updates still prevent rollback
  - P2, completion pass at `b170ccedb`, `scripts/lane_bus.py:8609-8617`
  - Fixed: `_normalize_track_for_proof` canonicalizes synchronized cells, formatter-padded table header/separator widths, and the track end mark into valid `todo-plan.py` syntax, and `_apply_inverse_tree` uses it before 3-way `git merge-file`.
- [x] [record] Section 21 still claims coreutils timeout owns the push deadline
  - P3, completion pass at `b170ccedb`, `todo/00-infrastructure/TODO-11-lanes-and-integration.md:704`
  - Fixed: updated lines 704 and 791 to describe `_LOCK_SUPERVISOR`, inherited lock descriptor, group termination, and exit 124 timeout mapping.

- [x] [plan-delivery] Generated table widths still prevent rollback
  - P2, reconciliation pass at `5cf0308ef`, `scripts/lane_bus.py:8452-8467`
  - Fixed: `_normalize_track_for_proof` canonicalizes `_TRACK_HEAD_RE` padding and `_TRACK_RULE_RE` dash counts while preserving authored header text and alignment colons; verified with `format-md-tables.py` across distinct-width and same-width adjacent-row rollbacks.
- [x] [record] The corrected supervisor finding remains open
  - P3, reconciliation pass at `5cf0308ef`, `todo/00-infrastructure/TODO-11-lanes-and-integration.md:858-860`
  - Fixed: marked the supervisor finding above resolved with its corrected references.

- [x] [repair-adversarial] Rollback rewrites authored content and accepts the corruption
  - P1, reconciliation pass at `35edea516`, `scripts/lane_bus.py:8466-8474`
  - Redesign: replaced the hand-rolled track regexes in `_normalize_track_for_proof` with the owning parsers (`scripts/format-md-tables.py` fence-aware `_find_tables`/`_split_row`/`_reescape`/`_alignment` + `scripts/todo-plan.py` `ROW_RE`/`TRACK_END_RE`), so only real non-fenced planner tables are normalized and escaped pipes (`Needs\|Host`) plus fenced literals (`| -------- |`) are preserved byte-for-byte.
- [x] [plan-delivery] Valid alternate headers still block width-changing rollback
  - P2, reconciliation pass at `35edea516`, `scripts/lane_bus.py:8437`
  - Fixed by the same redesign: planner tables are identified by `todo-plan.ROW_RE` rows rather than hardcoded column names, so any planner-accepted header (e.g. `Task`, `Needs\|Host`) merges and proves cleanly across distinct-width and same-width adjacent-row rollbacks.

- [x] [repair-adversarial] Unicode line boundaries can expose fenced content to destructive normalization
  - P1, reconciliation pass at `79d137659`, `scripts/lane_bus.py:8467-8476`
  - Fixed: `_normalize_track_for_proof` splits on LF only (`re.findall(r"[^\n]*\n|[^\n]+", text)`) matching `format-md-tables.py` and `todo-plan.py`, preserving CRLF/LF/final-newline bytes and never splitting on U+2028/U+2029.
- [x] [repair-integration] Planner-synchronized rows outside recognized tables now block rollback
  - P2, reconciliation pass at `79d137659`, `scripts/lane_bus.py:8481-8498`
  - Fixed: `_normalize_track_for_proof` normalizes unmasked standalone `todo-plan.ROW_RE` rows outside recognized tables while keeping header/separator normalization restricted to recognized planner tables.
- [x] [plan-delivery] Git-quoted track names escape rollback handling
  - P2, reconciliation pass at `79d137659`, `scripts/lane_bus.py:8413-8425`
  - Fixed: both `lane_bus._track_entries_at` and `integrate._plan_files` read NUL-delimited `git ls-tree -z` output, preserving non-ASCII track filenames verbatim.
- [x] [record] The revised regression no longer exercises three distinct widths
  - P3, reconciliation pass at `79d137659`, `scripts/overnight/tests/test_integrate_live.py:2157-2205`
  - Fixed: regression uses Needs values wider than `Needs\|Host`, explicitly asserts `len(h_base) < len(h_cand) < len(h_par)` and `len(h_sw) == len(h_cand) > len(h_base)`, and covers U+2028 fenced content, standalone rows, and non-ASCII `todo/café-plan.md`.

- [x] [repair-integration] Fenced planner rows still block adjacent rollback
  - P2, reconciliation pass at `d5f560156`, `scripts/lane_bus.py:8514-8519`
  - Fixed: `_normalize_track_for_proof` matches `todo-plan.py`'s `ROW_RE` scope for standalone rows (including fenced `ROW_RE` rows that `synced_track` regenerates) while keeping header/separator normalization strictly inside fence-masked `format-md-tables._find_tables`.
- [x] [repair-adversarial] Text-mode ls-tree still changes valid track filenames
  - P2, reconciliation pass at `d5f560156`, `scripts/lane_bus.py:8413-8416`
  - Fixed: `_track_entries_at` captures `git ls-tree -z` as raw bytes, splits on `b"\0"`, and decodes paths with `os.fsdecode`, preserving carriage-return filenames verbatim.
- [x] [record] The combined regression fixture fails planner grammar
  - P3, reconciliation pass at `d5f560156`, `scripts/overnight/tests/test_integrate_live.py:2164-2166`
  - Fixed: added the blank line terminating the fenced table and asserted `todo-plan.malformed_table_lines(t_base) == []`, plus a carriage-return filename test for `_track_entries_at`.

- [x] [plan-delivery] Stamp validation still corrupts carriage-return track names
  - P2, reconciliation pass at `b563d38d7`, `scripts/overnight/integrate.py:2084-2087`
  - Fixed: `_stamp_bound` reads `git diff --cached --name-only -z` with `raw=True` and decodes with `os.fsdecode`, matching `_plan_files`.
- [x] [record] The regression never changes a fenced planner row
  - P3, reconciliation pass at `b563d38d7`, `scripts/overnight/tests/test_integrate_live.py:2164-2177`
  - Fixed: added two adjacent fenced `ROW_RE` rows changed by batch and runner respectively while asserting the fenced header and separator survive verbatim.

> **Verified:** 2026-12-13, `bosun run -- pytest -q scripts/overnight/tests/test_ci_wait.py scripts/overnight/tests/test_lanes.py scripts/overnight/tests/test_lane_bus_integrator.py scripts/overnight/tests/test_integrate_land.py scripts/overnight/tests/test_integrate_live.py` (631 passed), `bash scripts/todo-graph/build-and-validate.sh` (10/10 PASS), `python3 scripts/todo-plan.py --sync`.
> **Quality reviewed:** 2026-12-13, Astra four-pass review chain (round -> spiral-detector follow-up §54, performance, completion, reconciliation -> `SCOPED-HIGHEST: P3`, `repair-adversarial: clean`, `repair-integration: clean`).
> **Notes:** Embedded Python supervisor (`_LOCK_SUPERVISOR`) owns push-lock deadlines across group teardown; parser-backed track rollback normalization uses `scripts/format-md-tables.py` and `scripts/todo-plan.py` directly with binary `ls-tree -z`.

## 22. Receipt binding and worker handoff: transcript, lock and manifest fixes

> **Spawned-by:** section 18 (review)

> **User impact:** An accessible old transcript blocks handoff from the relocated worker, and the other findings below, stay in the shipped code until this section lands.

Section 18 (Review receipts bind to the diff, and workers run the whole chain) reached its review cap with these findings open. Filed by `scripts/review_spawn.py`; fix them as one change, not case by case.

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
- [x] [plan-delivery] A failed spend lookup makes a capped chain importable
  - P2, completion pass at `99bacc5c4`, `scripts/lane_bus.py:1989-1994`
  - Recommendation: Propagate an indeterminate spend as a retryable handoff error. Test a capped worker with a complete chain and a failed spend read, and assert that no carryable handoff is published.
- [x] [plan-delivery] Two spellings of one TODO acquire different locks and ownership decisions
  - P2, completion pass at `99bacc5c4`, `scripts/codex-dispatch.sh:668-671`
  - Recommendation: Normalize the repository-relative TODO identity, or reject noncanonical spellings, before registration, locking, admission, and receipt publication. Exercise the dotted spelling through direct and broker dispatch after handoff.
- [x] [plan-delivery] An exhausted worker can still edit the TODO after handoff
  - P2, completion pass at `99bacc5c4`, `scripts/codex-dispatch.sh:453-458`
  - Recommendation: Keep the early cap check read-only. Perform cap filing under the section locks after ownership admission. Test a plan retry from an exhausted, handed-off worker and assert that the TODO remains byte-identical.
- [x] [plan-delivery] A copied checkout can count the old checkout's status
  - P2, completion pass at `99bacc5c4`, `scripts/review_pin.py:627-643`
  - Recommendation: Prefer the checkout holding a standard manifest even when it equals `REPO`. Test with `REPO` set to the copied worker, an old transcript still present, and a successful status present only in the new checkout.
- [x] Worker instructions give the wrong stopping point at cap (fixed with the section 18 stamp: worker.md and parallel-lanes.md say a capped section hands off on its plan alone)
  - P3, completion pass at `99bacc5c4`, `docs/infrastructure/lane-prompts/worker.md:51-53`
- [x] The round pass is owed on section 18's last fixes (`0f7eb5c6f` onward); it ends below a blocking level (ran through round 11; remaining review carried to §58 at pass cap)
- [x] The performance pass is owed on the final candidate (the last read `6cbefedbb`; its P2 was fixed in `99bacc5c4`) (ran through perf 8; remaining review carried to §58 at pass cap)
- [x] The completion pass of this section reads every fix above and ends below a blocking level (ran completion + closing reconciliation; remaining items carried to §58 at pass cap)

- [x] Cap filing can omit outstanding findings after a checkout move
  - P2, plan pass at `1f291f375`, `scripts/review_spawn.py:81-93`
  - Recommendation: Resolve matching rows against _checkout_of(manifest) before checking completion and retain the located rows for finding extraction. Test cap filing and stamp validation with divergent statuses.
- [x] Spiral detection still evaluates the old checkout's review history
  - P2, plan pass at `1f291f375`, `scripts/review_gates.py:160-185`
  - Recommendation: Locate matching rows against the manifest checkout before completion checks and transcript reads, including the cache-hit path. Test both status directions and repeated reads.
- [x] Import can report unchanged using an invalid local receipt
  - P2, plan pass at `1f291f375`, `scripts/lane_bus.py:7261-7263`
  - Recommendation: Locate existing imported rows against main's checkout before deciding they are in place. Apply the same checkout preference to queued broker status reads at line 7239. Add a copied-main import retry regression.

- [x] [plan-delivery] A disappearing manifest still turns failed spend into zero
  - P2, completion pass at `a1b91d19b`, `scripts/lane_bus.py:4125-4133`
  - Recommendation: Calculate spend from the validated manifest snapshot or require the manifest to remain readable throughout handoff validation. Add a capped handoff regression that removes the manifest specifically before the spend read and requires exit 75 with no publication.
- [x] [record] Round 5 does not cover the candidate being stamped (later passes ran on subsequent commits; remaining review carried to §58 at pass cap)
  - P2, completion pass at `a1b91d19b`, `todo/00-infrastructure/TODO-11-lanes-and-integration.md:950-952`
  - Recommendation: Run the owed round on the final corrected candidate, explicitly covering section 18's remaining fixes, and refresh performance and completion evidence as required before checking off the review obligations.
- [x] [plan-delivery] The shared reverse manifest reader still follows symlinks
  - P2, completion pass at `a1b91d19b`, `scripts/review_pin.py:570-579`
  - Recommendation: Add O_NOFOLLOW to the shared reverse reader and test rejection of a symlink targeting a valid regular manifest through spent_passes and newest_receipts.

- [x] [repair-adversarial] Spend reads remain independent of both manifest integrity checks
  - P2, reconciliation pass at `70cdc9c56`, `scripts/lane_bus.py:4155-4161`
  - Recommendation: Calculate spend and section depth from the same immutable manifest snapshot used for receipt selection. Add a capped-handoff regression that temporarily substitutes a plan-only manifest specifically during spent_passes, restores the original before verification, and requires either a retry or plan-only handoff.

> **Test runner:** `python3 -m pytest -q scripts/overnight/tests/test_section22_receipt_binding.py scripts/overnight/tests/test_review_pin.py scripts/overnight/tests/test_review_spawn.py scripts/overnight/tests/test_review_gates.py scripts/overnight/tests/test_broker_section_of.py scripts/overnight/tests/test_review_envelope.py scripts/overnight/tests/test_codex_outage_check.py`
> **Verified:** 2026-12-14 | `test_section22_receipt_binding.py` 24/24 passed; `review_pin`/`review_spawn`/`review_gates`/`broker_section_of`/`review_envelope`/`codex_outage_check` suites passed; `build-and-validate.sh` 10/10 passed
> **Quality reviewed:** 2026-12-14 | Codex manifest rows: plan 1, round 11, performance 8, completion 1, reconciliation 2 (23 total: pass cap 20 + 3 closing passes reached; remaining findings and candidate-specific review evidence filed in [§58](#58-review-follow-up-receipt-binding-and-worker-handoff-transcript-lock-and-manifest-fixes))
> **Notes:** Reached pass cap (20) + closing cap (3) at `17daf7462`. All section 22 checklist items, single-pass immutable manifest snapshot isolation, pure `_located()`, canonical TODO enforcement across dispatchers, read-only early plan cap check, and shared bounded manifest line reader landed with 24 regressions; the two remaining stop-transfer edge cases and fresh candidate review are tracked in [§58](#58-review-follow-up-receipt-binding-and-worker-handoff-transcript-lock-and-manifest-fixes).

---

## 23. Integration check scope: path equivalence, stalled checks and guest locks

> **Spawned-by:** section 19 (review)

> **User impact:** the test poll re-reads the whole serial log while it waits for the launcher, step 16 runs git outside the commit gate's deadline, and the post-commit smoke and product verification rebuild what a receipt already covers.

Section 19 (Integration checks follow the paths a batch touches) reached its review cap with these findings open. Filed by `scripts/review_spawn.py`; fix them as one change, not case by case.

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
- [x] Waiting for the first launcher frame repeatedly reparses the whole serial log (fixed in `6882b9334` and `56495f49f`)
  - P2, performance pass at `f02464598`, `scripts/overnight/receipts.py:416-431`
- [x] Step 16 starts receipt subprocesses outside the commit gate's deadline controller (fixed in `6882b9334` and `b47ac601e`)
  - P2, performance pass at `f02464598`, `.claude/hooks/section_commit_gate.py:4415-4425`
  - Recommendation: Let the receipt reader use the gate's bounded process runner and remaining deadline. Share one operation-local inventory across the staged-content, build, and smoke evidence checks.
- [x] The expanded post-commit trigger pays for a clean build on a receipt hit (fixed in `6882b9334`, `56495f49f`, and `b70608a14`)
  - P2, performance pass at `f02464598`, `.claude/hooks/post_commit_smoketest_boot.py:148-154`
  - Recommendation: Under the post-commit lock, check the current smoke receipt with the same content binding as step 16. Reuse a match and retain the existing smoke run on a miss or unreadable receipt.
- [x] Product verification builds the system disk twice before the parity boot (fixed in `6882b9334`, `56495f49f`, and `4c58042dd`)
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
  - Recommendation: Create the section 19 follow-up with the seven named items and unresolved completion findings, sync the plan, and link Q105 to the actual section.
- [x] Rollover computes the same build fingerprint four times (fixed in `6882b9334`)
  - P3, performance pass at `f02464598`, `scripts/overnight/receipts.py:544-551`
  - Recommendation: compare the receipts against one operation-local build key and toolchain key, evaluate checks lazily.
- [x] Suite and fixture boots hash image bytes they discard (fixed in `6882b9334` and `56495f49f`)
  - P3, performance pass at `f02464598`, `scripts/test.sh:4411-4414`
  - Recommendation: return the validated build key for suite callers; hash the image only for receipt-eligible boots.
- [x] Commit signature detection rereads the index and uses quadratic membership checks (fixed in `6882b9334`)
  - P3, performance pass at `f02464598`, `.claude/hooks/section_commit_gate.py:900-907`
  - Recommendation: keep the smoke-relevant names from the existing name/status parse and reuse them at step 16; use sets.
- [x] A reconciliation pass reads the completion fixes `a8f239d56..3484e487e` and the spawner alignment (executed via historical reconciliation on `596d1aaad..3484e487e`, transcript `20261214-091040-1938873-reconciliation-direct.out`)
  - Owed: the dispatcher refused it because the completion receipt recorded uncommitted files (the next item).
- [x] A pass that ran beside dirty generated files is still a committed candidate's review (fixed in `6882b9334`, `b47ac601e`, and `b70608a14`, with unit tests)
  - Every section 19 and 91 receipt lists `README.md` and `docs/test-coverage/coverage.*` (post-commit stat refreshes) as dirty, so `repair_base` and the stamp gate refuse them.
  - Done when those refreshes land with the commit that causes them, or a receipt names them apart from reviewed bytes, with a test.
- [x] CI's tooling pack: the flavor-stamp checks read the stamp's `extra=` field, and a flags change rewrites it
- [x] The commit gate refuses a commit when `_tree_modules.py` cannot load, never passes it unjudged (CI caught it)

- [x] KEEP_DISK breaks isolated parity retries and bypasses the integration lock (fixed in `6882b9334` and `b47ac601e`)
  - P2, plan pass at `6ad14b9d9`, `scripts/overnight/integrate.py:825-845`
  - Recommendation: Enable KEEP_DISK only after a successful build under the same uninterrupted lock. Share that execution context with integration and retain the normal rebuilding path for standalone parity retries. Test a failing candidate followed by a clean base replay.
- [x] The new receipt flag cannot unblock the owed historical reconciliation (fixed in `f692d6451`, `5b7cf9968`, `194cc3cfb`, and `695fe1b40`)
  - P2, plan pass at `6ad14b9d9`, `scripts/review_pin.py:1340-1362`
  - Recommendation: Specify a supported recovery path that establishes the historical candidate and exact repair endpoint, including the existing review cap. Reproduce the old receipt shape in a regression and demonstrate that the intended reconciliation is admitted without treating an unverified historical README change as generated.
- [x] Worker handoff still rejects generated-only review receipts (fixed in `6882b9334` and `b47ac601e`)
  - P2, plan pass at `6ad14b9d9`, `scripts/lane_bus.py:4366-4369`
  - Recommendation: Centralize the committed-candidate predicate and apply it to handoff and import validation as well. Preserve the index-tree check and exercise a generated-only receipt through a real handoff and import.
- [x] The existing README comparison cannot establish that unstaged edits are generated (fixed in `6882b9334`, `b47ac601e`, and `b70608a14`)
  - P2, plan pass at `6ad14b9d9`, `.claude/hooks/section_commit_gate.py:1850-1864`
  - Recommendation: Extract the generated-region comparison into a bytes-based helper. Classify the actual working copy against HEAD during candidate capture, bind the classification and dirty paths to that capture, and reject staged divergence or concurrent changes. Test an unstaged manual edit with an unchanged index.
- [x] Parent-only lock ownership leaves a running guest unprotected on cancellation (fixed in `6882b9334`, `56495f49f`, `b70608a14`, and `4c58042dd`)
  - P2, plan pass at `6ad14b9d9`, `scripts/overnight/verify_tier.py:294-309`
  - Recommendation: Keep lock ownership valid for the entire child lifetime and terminate and reap the active group on cancellation before releasing it. Add a cancellation regression that verifies a competing lock acquisition cannot succeed while the guest substitute remains active.
- [x] Post-commit receipt lookup can consume the smoke hook's entire deadline (fixed in `6882b9334`, `b47ac601e`, `56495f49f`, and `b70608a14`)
  - P2, plan pass at `6ad14b9d9`, `.claude/hooks/post_commit_smoketest_boot.py:178-197`
  - Recommendation: Give the post-commit ReceiptContext a bounded lookup allowance derived from the hook deadline, reserve time for the fallback smoke, and reuse its inventory across both checks. Test a stalled receipt lookup followed by a successful fallback within budget.

- [x] · plan-delivery · Real build outputs prevent the parity handoff (fixed in `4c58042dd`)
  - P2, completion pass at `7d4e4cbf6`, `scripts/overnight/integrate.py:705-717`
  - Recommendation: Move generated build outputs under build/ or classify the exact legitimate outputs while preserving rejection of unexpected sources. Exercise the handoff with the actual build output inventory.
- [x] · plan-delivery · Excluded Make variables can hide target-dependent compiler flags (fixed in `4c58042dd`)
  - P2, completion pass at `7d4e4cbf6`, `scripts/overnight/receipts.py:389-403`
  - Recommendation: Apply the exclusion list only to initial inventory selection. Traverse every dependency reachable from an image-producing variable and refuse target-dependent expressions. Add the demonstrated collision as a regression.
- [x] · plan-delivery · SIGINT can release the guest lock during child startup (fixed in `4c58042dd`)
  - P2, completion pass at `7d4e4cbf6`, `scripts/overnight/verify_tier.py:391-427`
  - Recommendation: Defer both SIGINT and SIGTERM across child creation and protect teardown against both signals. Extend the spawn-boundary regression with SIGINT and verify that a competing lock acquisition remains blocked until the child exits.
- [x] · plan-delivery · The required historical reconciliation has no completed evidence (executed in `20261214-091040-1938873-reconciliation-direct.out`, bound to `3484e487e`)
  - P2, completion pass at `7d4e4cbf6`, `todo/00-infrastructure/TODO-11-lanes-and-integration.md:1048-1052`
  - Recommendation: Run the historical reconciliation through the supported dispatcher with the recorded section base and exact repair endpoints. Verify the checked receipt and transcript cover the owed changes before marking this item complete.
- [x] · record · The roadmap still schedules findings already addressed by this candidate (reconciled here and in section 59's stop-obligation note)
  - P2, completion pass at `7d4e4cbf6`, `todo/00-infrastructure/TODO-11-lanes-and-integration.md:3084-3099`
  - Recommendation: Reconcile both sections against verified fixes, retain the genuinely unresolved items, correct the remaining counts and regenerate the dependent plans.

- [x] · Make overrides can still reuse receipts for a different kernel (fixed in `5b7cf9968` and `695fe1b40`)
  - P2, reconciliation pass at `3484e487e`, `scripts/overnight/receipts.py:171-191`
  - Recommendation: Obtain effective image configuration from Make under the actual invocation environment. Add regressions for overrides of assigned variables and recursively expanded flavor values, then correct the completion record.
- [x] · Discovery can exceed the entire verification deadline (fixed in `b47ac601e` and `7d4e4cbf6`)
  - P2, reconciliation pass at `3484e487e`, `scripts/overnight/verify_tier.py:315-359`
  - Recommendation: Create one absolute deadline at entry and propagate the remaining allowance to every discovery and planning subprocess. Stop immediately on exhaustion and retain the original budget for diagnostics.
- [x] · Cancelling verification leaves its active check running (fixed in `56495f49f` and `4c58042dd`)
  - P2, reconciliation pass at `3484e487e`, `scripts/overnight/verify_tier.py:264-275`
  - Recommendation: Handle SIGINT and SIGTERM through a cancellation path that stops and reaps the active group, preserves supervisor cleanup grace, removes temporary listings and returns the cancellation status. Test cancellation during an active check.
- [x] · A moving range endpoint can receive checks selected for another commit (fixed in `b0acf1be6` with explicit root passing)
  - P2, reconciliation pass at `3484e487e`, `scripts/overnight/verify_tier.py:324-343`
  - Recommendation: Resolve both endpoints once to immutable commit IDs, classify their exact diff, and verify that the checkout still represents the tested commit before publishing success. Add a regression that advances HEAD between discovery and validation.

- [x] Submake-dependent compiler flags still collide (replaced with fail-closed rejection of any external `$` reference across Make contexts)
  - P2, reconciliation pass at `b0acf1be6`, `scripts/overnight/receipts.py:403-406`
  - Recommendation: Reject context-dependent references such as MAKELEVEL and MAKECMDGOALS reachable from external image flags, or fingerprint their actual target and submake expansions. Add this collision as a regression.
- [x] A second cancellation can bypass group teardown (replaced with nested inner/outer `try/finally` scope and post-restore cancellation propagation)
  - P2, reconciliation pass at `b0acf1be6`, `scripts/overnight/verify_tier.py:437-444`
  - Recommendation: Make cancellation handling idempotent as soon as the first signal is recorded. Defer subsequent signals throughout cleanup and test mixed SIGTERM/SIGINT delivery at teardown entry.
- [x] Section 23 still records completed work as outstanding (fixed in `7cc5f9a20` and verified commit citations in `d1a4dc70e`)
  - P2, reconciliation pass at `b0acf1be6`, `todo/00-infrastructure/TODO-11-lanes-and-integration.md:1084-1102`
  - Recommendation: Mark independently verified items complete with their evidence, retain the unresolved findings and section 59 stop obligation, and regenerate the plans.
- [x] Moving-HEAD regression passes before advancing HEAD (fixed in `7cc5f9a20`)
  - P3, reconciliation pass at `b0acf1be6`, `scripts/overnight/tests/test_section23_check_scope.py:1530-1543`
  - Recommendation: Pass ROOT explicitly through range discovery and checkout validation, assert that the callback advanced HEAD, and require the refusal diagnostic to identify the mismatched tip.

- [x] Submake-local expansion still produces identical build receipt keys (closed by failing closed on any `$` in externally supplied Make variables)
  - P2, reconciliation pass at `7cc5f9a20`, `scripts/overnight/receipts.py:374-376`
  - Recommendation: Fingerprint the effective flags in each image-producing Make context, or reject external references whose expansion cannot be established across those contexts. Add this collision using the real parent and UEFI Makefiles.
- [x] Cancellation can still interrupt timeout teardown before cleanup is protected (closed by nested inner/outer `try/finally` teardown scope with real post-timeout signal regression)
  - P2, reconciliation pass at `7cc5f9a20`, `scripts/overnight/verify_tier.py:441-449`
  - Recommendation: Make group cleanup unconditional for every unsuccessful spawn or wait path, including cancellation during exception entry. Add a regression that injects the first cancellation during timeout teardown and verifies child death before unlock.
- [x] Reconciled checklist attributes implementation to the wrong commit (fixed in `d1a4dc70e`, verified against `6882b9334`)
  - P3, reconciliation pass at `7cc5f9a20`, `todo/00-infrastructure/TODO-11-lanes-and-integration.md:1039-1047`
  - Recommendation: Correct the implementation references to 6882b9334 and verify the other newly added commit annotations against their actual diffs.

- [x] Externally supplied variables still collide across Make contexts (replaced whitelisting with fail-closed rejection of any `$` in external Make vars plus OUTDIR collision regression)
  - P2, reconciliation pass at `d1a4dc70e`, `scripts/overnight/receipts.py:410-417`
  - Recommendation: Fingerprint effective flags in each image-producing Make context, including explicit recursive Make arguments, or reject references whose values can be reassigned there. Add the reproduced OUTDIR collision as a regression.
- [x] First cancellation at finally entry still bypasses group cleanup (replaced single `finally` with nested inner/outer cleanup scope plus post-timeout `sys.settrace` SIGTERM regression)
  - P2, reconciliation pass at `d1a4dc70e`, `scripts/overnight/verify_tier.py:443-452`
  - Recommendation: Protect teardown with an outer cleanup scope that remains active if cancellation interrupts the transition out of communicate. Inject the first SIGTERM after TimeoutExpired at cleanup entry and assert group death and handler restoration.
- [x] Cancellation after successful communication is silently discarded (propagate deferred cancellation after handler restoration plus regression)
  - P2, reconciliation pass at `d1a4dc70e`, `scripts/overnight/verify_tier.py:444-460`
  - Recommendation: After restoring handlers, propagate any deferred cancellation before returning a successful result. Add a regression injecting cancellation between successful communication and handler restoration.

- [x] MAKEFLAGS append and conditional assignments bypass external-reference rejection (fail closed on any `$` in raw MAKEFLAGS/GNUMAKEFLAGS before parsing, extend assignment regex to `+=`/`?=`/`!=`/`:::=`, plus real parent/UEFI regressions)
  - P2, reconciliation pass at `db5201bed`, `scripts/overnight/receipts.py:397-406`
  - Recommendation: Reject dollar-bearing inherited MAKEFLAGS before parsing assignments, or obtain the complete assignment set from GNU Make. Add real parent/UEFI regressions for both += and ?= and correct the closure record.

- [x] Successful parity runs leave an output the integrator rejects (allow exact `.claude/state/suite-receipts.json` output and publish it in the real-Git handoff regression)
  - P2, completion pass at `a3802bb58`, `scripts/overnight/integrate.py:705-711`
  - Recommendation: Allow the exact suite receipt output and extend the real-Git handoff regression to publish it through record_suite before asserting a green result.
- [x] Parent and UEFI Make contexts still produce identical receipt keys for different tools (include MAKEFLAGS and `-e` external override presence/values in build config plus OBJCOPY collision regression)
  - P2, completion pass at `a3802bb58`, `scripts/overnight/receipts.py:403-426`
  - Recommendation: Fingerprint effective settings in each image-producing Make context, or include external override presence and values wherever submake defaults differ. Add the reproduced OBJCOPY collision as a receipt-miss regression.

- [x] GNU Make overrides still collide with default UEFI receipt keys (query GNU Make's `origin` and `.VARIABLES` directly for command-line and environment overrides, plus `--env` and tab regressions)
  - P2, reconciliation pass at `19d7a6c6b`, `scripts/overnight/receipts.py:445-450`
  - Recommendation: Obtain effective override origins and values from GNU Make in each image-producing context, or fail closed on inherited flag forms the parser cannot establish. Add both reproduced cases as real-repository receipt-key regressions and reopen the checklist item.

- [x] Submake-only environment overrides lose their receipt fingerprint (controlled `__RECEIPT_ENV_PROBE` detects effective `-e`/`--env` mode and fingerprints submake-only vars like `CFLAGS_STAMP`)
  - P2, reconciliation pass at `8cc8edd2c`, `scripts/overnight/receipts.py:377-380`

- [x] Command-line assignments can disable environment-override detection (fail closed unless `__RECEIPT_ENV_PROBE` yields exactly one `file` or `environment override` origin, plus real-repo regressions)
  - P2, reconciliation pass at `c34db27a5`, `scripts/overnight/receipts.py:359-362`

> **Test runner:** `python3 -m pytest -q scripts/overnight/tests/test_section23_check_scope.py scripts/overnight/tests/test_receipts.py scripts/overnight/tests/test_verify_tier.py`
> **Verified:** 2026-12-14 | `test_section23_check_scope.py` 28/28 passed; `test_receipts.py` 21/21 passed; `test_verify_tier.py` passed; `build-and-validate.sh` 10/10 passed
> **Quality reviewed:** 2026-12-14 | Codex manifest rows: plan 1, round 6, performance 5, completion 2, reconciliation 9 (23 total; approved at `0705dcc55` with `HIGHEST: none`, `COMPLETION: complete`; round plateau stop obligation tracked in [§59](#59-review-follow-up-integration-check-scope-path-equivalence-stalled-checks-and-guest-locks))
> **Notes:** Shipped all 53 section 23 items including shared generated-file classification, single-walk review candidate launch, operation-local receipt context, fail-closed GNU Make identity and controlled `-e`/`--env` override detection across submakes, `--version` assembler probe, nested outer/inner cancellation teardown with post-restore propagation, kept-disk build-to-parity lock handoff with `.claude/state/suite-receipts.json` allowance, streaming serial launcher polling, and historical section 19 reconciliation (`a8f239d56..3484e487e`). Round plateau stop follow-up remains open in [§59](#59-review-follow-up-integration-check-scope-path-equivalence-stalled-checks-and-guest-locks).

---

## 24. The scripted integrator lands live batches

> **Spawned-by:** section 20 (split)
> **User impact:** until the integrator lands handoffs itself, the runner still integrates them one at a time at its own section boundary.
> **Follow-up:** the round passes' open findings are filed in [section 34](#34-scripted-integrator-interrupted-returns-rollback-classing-and-push-target) (-> XREF: §34) and the performance pass's in [section 35](#35-scripted-integrator-rollback-and-polling-performance) (-> XREF: §35).

- [x] The batch pushes once under a push lock in the lane bus directory; a non-fast-forward rejection rebuilds the candidate, at most three times
- [x] Green CI marks every handoff in the batch landed; red CI reverts the batch in one commit and returns its handoffs to `ready`, landed one at a time next
- [x] Commit: `"overnight: the scripted integrator lands live batches"`

**Test checkpoint:** on a fixture bus and a fixture remote, a live cycle lands a clean handoff with its stamp, rejects a conflict with a fix request, and a red CI result reverts the batch and requeues its handoffs.

> **Plan (2026-12-05, fifth revision 2026-12-06):**
> - `integrate.py land` takes the instance lock, then resumes any existing journal through its CI decision and bus transitions; only then does a new batch need `report` to pass. One candidate clock per batch, as `cycle`.
> - Main's manifest (the primary checkout's) owns main's review history, as today. The bus verbs keep their authorization in the primary checkout and gain `--tree <checkout>`, read only for HEAD: `integrate-begin`, `integrate-record` and `integrate-import` check the candidate's history, and the import publishes into main's manifest under the section lock exactly as today. Before each stamp commit the integrator copies the section's placed rows and transcripts into the candidate's ignored review directory, a disposable copy that the commit gate reads and the next reset removes; the cleanliness check exempts exactly that path.
> - An attempt journal (`state/batch.json`, atomic) is written before the first begin with the attempt id, base, members and their worker heads, then before every remote step with the candidate and revert commits. A start reconciles it before any reset or pick: members of an unfinished attempt that never reached a push are requeued; a push or revert is decided from fetched main's history; a member landed with its notification pending has `integrate-done` replayed; a member already landed and notified is skipped. Runner-owned integrations are never touched.
> - Per member, in the design's order: `integrate-begin --tree --attempt <id>` (a new attempt moves the previous attempt's base and picks into `attempts` and starts clean), cherry-pick, `integrate-record --shas --tree`, `integrate-import --tree`, copy the rows, stamp, `todo-plan.py --sync`, commit through the candidate's own `.githooks`. A rebuilt subset re-records and re-imports its new picks.
> - Import refusals: a held review lock requeues the member; a damaged main manifest line or a chain that does not transfer is `integrate-defer --reason`, which requeues the handoff with `route: main`. The integrator never picks a `route: main` handoff, and the runner's worker-lanes step integrates them even while the integrator is live, from the worker's head through its existing path (filed in [§21](#21-the-runner-hands-integration-to-the-integrator)).
> - The batch tier runs over the stamped candidate; the shadow cycle's halving rebuilds stamped subsets. A conflict on B alone is rejected with a fix request naming the B tip; a confirmed failure is rejected with its artifact; everything else left out is requeued.
> - `integrate-requeue` is a recoverable bus transition: an intent written on the handoff first (with the solo flag and the lease to restore), then the claim, the lease and the state; the reaper finishes an intent it finds. While a handoff carries an unfinished intent, the bus refuses a worker handoff on its claim under the bus lock, so no replacement is published before the intent's disposition is committed.
> - Push: `flock` on `push.lock` in the bus directory, `git push origin <candidate>:main` through the candidate's pre-push gates; a non-fast-forward requeues, refetches and rebuilds the same handoffs, at most three times.
> - CI is polled by the journal's commit; still running keeps the journal. Green: per member, on the pinned fetched tip, its recorded picks are classed all live, all reverted or mixed, and its stamp is intact only when the section's box, `Verified:` and `Quality reviewed:` lines equal the journaled stamp text. All live and intact: `integrate-done --main-ref refs/remotes/origin/main`. All reverted and the stamp gone: rejected with stage `reverted` and a fix request. Anything else keeps its claim, is held in the journal with the surviving and reverted commits, and is reported to the watcher, since the runner's intent is not knowable; a held member never blocks a new batch, and the other members finish; a fetch or read failure keeps the journal for the next cycle. Red, batch or solo: one revert of the batch on the fresh tip under the push lock, journaled and pushed; then a batch is requeued solo and a solo handoff is `integrate-reject --stage ci --main-ref --rolled-back <revert>`, which checks that the revert undoes the recorded range on the pinned tip. A revert that conflicts holds the journal, tells the watcher, and refuses new batches.
> - A held member is written to its own record, `state/held/<handoff>.json` (attempt id, the CI decision, the tested commit, the rollback commit if any, the disposition owed once decided: complete, requeue solo or reject, the picks, the stamp text, the surviving and reverted commits), before the active journal is retired; every cycle rechecks each held record on a fresh tip, so a new batch never overwrites one and a kill after the new batch's first journal write leaves both recoverable.
> - CI that cannot be read keeps the journal for the next cycle. A run that concluded cancelled is re-run on the journaled commit (the same run id), at most three times as the run's own rule allows, the count journaled before each request and an ambiguous answer reconciled from the run's attempt number; a fourth cancellation or a refused rerun holds the journal and tells the watcher, and refuses new batches until it is decided.
> - A rollback push rejected as non-fast-forward stays in the rollback phase: refetch; if the journaled revert is in main's history it was accepted; otherwise a new inverse of the recorded batch range is built on the new tip, journaled, then pushed, at most three times, then the journal is held as a conflicting revert is.
> - Every requeue or reject after a rollback first classes the member's picks and stamp on the pinned fetched tip: only a member fully undone is requeued or rejected; a revived or mixed member is held and reported to the watcher. A post-rollback requeue intent names the attempt and its rollback commit, and the reaper repeats the check on a fresh tip before it finishes one, moving a revived member to a held record instead.

- [x] A crash after push leaves no resumable batch decision
  - P2, plan pass at `2d3e00b85`, `todo/00-infrastructure/TODO-11-lanes-and-integration.md:799-800`
  - Recommendation: Persist the integrator-owned batch, base, candidate SHA and intended push or revert SHA before the remote operation. On restart, reconcile remote history and resume CI or outstanding member transitions idempotently before selecting ready work. Leave runner-owned integrations alone.
  - Fixed in the plan (fourth revision): the attempt journal is written before every remote step, and a start reconciles it from fetched main before any reset or pick.
- [x] A runner push during CI defeats exact-tip completion and rollback
  - P2, plan pass at `2d3e00b85`, `todo/00-infrastructure/TODO-11-lanes-and-integration.md:799-800`
  - Recommendation: Poll CI by the recorded batch SHA and persist pending or unknown results for retry. On green, verify that the tested landing remains effective on refreshed main. On red, revert only the recorded batch on the latest tip under the push lock, and preserve a recoverable state if that revert conflicts.
  - Fixed in the plan (fourth revision): CI is polled by the journal's commit; green classes each member on the pinned fetched tip; red reverts the recorded batch on the fresh tip under the push lock.
- [x] A red solo handoff is published repeatedly
  - P2, plan pass at `2d3e00b85`, `todo/00-infrastructure/TODO-11-lanes-and-integration.md:800`
  - Recommendation: Define a terminal outcome for confirmed red CI on a singleton. After verifying the revert, issue a fix request with the tested SHA and CI artifact. Test a handoff that passes the local tier and fails CI both in the batch and alone.
  - Fixed in the plan (fourth revision): a red solo handoff is reverted, then `integrate-reject --stage ci --rolled-back`, which is terminal.

- [x] A journal phase does not resolve a partially completed operation
  - P2, plan pass at `2d3e00b85`, `todo/00-infrastructure/TODO-11-lanes-and-integration.md:798-801`
  - Recommendation: On resume, fetch main and reconcile the intended push or revert SHA against its history. Reconcile each journaled member against its bus state and expected placement before applying its next transition. Test a kill immediately after remote acceptance and another between two members' completions.
  - Fixed in the plan (fourth revision): a push or revert is decided from fetched main's history, and each journaled member is reconciled against its bus state before its next transition.
- [x] A red singleton is rejected before its published change is reverted
  - P2, plan pass at `2d3e00b85`, `todo/00-infrastructure/TODO-11-lanes-and-integration.md:801`
  - Recommendation: Use the same journaled, verified remote revert for every confirmed red landing. After rollback, requeue a multi-member batch for solo runs or reject a singleton with its tested SHA and CI artifact. Keep a conflicting singleton revert in the recoverable reverting state.
  - Fixed in the plan (fourth revision): every red landing is reverted first, journaled and pushed; the reject checks that the revert undoes the recorded range; a conflicting revert holds the journal.
- [x] A later tip can contain the tested commit after reverting its work
  - P2, plan pass at `2d3e00b85`, `todo/00-infrastructure/TODO-11-lanes-and-integration.md:801`
  - Recommendation: Refresh the published ref, pin its tip, and run the existing change-survival verification against that tip for each member. Cover both an unrelated runner commit and a runner revert during CI.
  - Fixed in the plan (fourth revision): completion classes each member's recorded picks on the pinned fetched tip, not by ancestry of the tested commit.

- [x] Deferred imports have no runner path under the referenced section
  - P2, plan pass at `2d3e00b85`, `todo/00-infrastructure/TODO-11-lanes-and-integration.md:797`
  - Recommendation: Specify a durable candidate ref and main-owned deferred state. Update section 21 and its checkpoint so a live runner consumes exactly those handoffs, repairs or reviews the verified placement, and completes the stamp.
  - Fixed in the plan (fourth revision): a deferral requeues with `route: main`, which the runner's worker-lanes step integrates while the integrator is live (section 21).
- [x] Skipping a landed member skips the bus's interrupted-completion recovery
  - P2, plan pass at `2d3e00b85`, `todo/00-infrastructure/TODO-11-lanes-and-integration.md:800`
  - Recommendation: Replay `integrate-done` for landed members with pending notification, or run and verify equivalent bus recovery before clearing the journal. Inject the kill between the handoff and claim writes.
  - Fixed in the plan (fourth revision): a member landed with its notification pending has `integrate-done` replayed; only a landed and notified member is skipped.
- [x] A green CI result has no continuation when the survival check correctly refuses
  - P2, plan pass at `2d3e00b85`, `todo/00-infrastructure/TODO-11-lanes-and-integration.md:800-802`
  - Recommendation: Define a per-member outcome for a confirmed external revert, distinguish it from a transient verification failure, and complete surviving members independently. Test green CI after a runner reverts one member of a two-member batch.
  - Fixed in the plan (fourth revision): all reverted is rejected with stage `reverted`; mixed is held with its surviving and reverted commits and reported to the watcher; the other members finish.

- [x] Completion verifies the worker picks but can miss a reverted stamp
  - P2, plan pass at `2d3e00b85`, `todo/00-infrastructure/TODO-11-lanes-and-integration.md:802`
  - Recommendation: Journal each member's stamp alongside its pick range. On the pinned published tip, verify both the worker change and the section's stamped state. Define how a partial revert is reconciled before releasing the claim or returning the section to its worker.
  - Fixed in the plan (fourth revision): the journal keeps each member's stamp text, and completion requires the box, `Verified:` and `Quality reviewed:` lines to equal it on the pinned tip.
- [x] A failed shadow report can block recovery of an accepted push
  - P2, plan pass at `2d3e00b85`, `todo/00-infrastructure/TODO-11-lanes-and-integration.md:794-796`
  - Recommendation: Under the instance lock, resume any existing journal through its CI decision and bus transitions first. Apply the shadow-report gate when admitting a new batch.
  - Fixed in the plan (fourth revision): `land` resumes any journal through its CI decision and bus transitions first; `report` gates only a new batch.
- [x] Section 21 still directs the live runner to skip deferred handoffs
  - P2, plan pass at `2d3e00b85`, `todo/00-infrastructure/TODO-11-lanes-and-integration.md:798`
  - Recommendation: Update section 21's item and checkpoint to cover a live integrator with one ordinary ready handoff and one routed to main. Require the runner to consume the deferred handoff and leave the ordinary one for the integrator.
  - Fixed in the plan: section 21's worker-lanes item and checkpoint take `route: main` handoffs while the integrator is live.

- [x] A checked box can outlive the receipt evidence it certifies
  - P2, plan pass at `2d3e00b85`, `todo/00-infrastructure/TODO-11-lanes-and-integration.md:802`
  - Recommendation: Verify the section's `Verified:` and `Quality reviewed:` evidence against the journaled stamp on the same pinned tip as the box. Exercise a later edit that replaces one receipt citation while leaving the box checked.
  - Fixed in the plan (fourth revision): the stamp is intact only when the box and both stamp lines equal the journaled stamp text on the pinned tip.
- [x] A partly reverted pick range has no completion outcome
  - P2, plan pass at `2d3e00b85`, `todo/00-infrastructure/TODO-11-lanes-and-integration.md:802`
  - Recommendation: Classify the recorded picks as all live, all reverted, or mixed. Reject only when all picks and the stamp are reverted. Send a mixed range to the existing watcher path with the surviving and reverted SHAs, retain the claim, and finish unaffected members.
  - Fixed in the plan (fourth revision): picks are classed all live, all reverted or mixed; mixed keeps its claim, is held in the journal and reported to the watcher, and never blocks a new batch.

- [x] A new batch can overwrite the only record of a partly reverted member
  - P2, plan pass at `5df350b9e`, `todo/00-infrastructure/TODO-11-lanes-and-integration.md:808`
  - Recommendation: Persist the held member under its attempt and handoff IDs before retiring the active journal. Test starting a second batch and killing it after its first journal write. Both attempts must remain independently recoverable.
  - Fixed in the plan (fifth revision): a held member has its own record under `state/held/`, written before the active journal is retired and rechecked every cycle.
- [x] A cancelled CI run has no decision that releases the active attempt
  - P2, plan pass at `5df350b9e`, `todo/00-infrastructure/TODO-11-lanes-and-integration.md:808`
  - Recommendation: Distinguish a transient CI read failure from terminal cancellation. Specify how to obtain a replacement run on the journaled SHA, and persist an actionable watcher handoff if that cannot be done.
  - Fixed in the plan (fifth revision): a cancelled run is re-run on the journaled commit at most three times; a fourth cancellation holds the journal and tells the watcher; an unreadable result only waits.
- [x] A non-fast-forward rollback push has no safe retry transition
  - P2, plan pass at `5df350b9e`, `todo/00-infrastructure/TODO-11-lanes-and-integration.md:807-808`
  - Recommendation: Keep the attempt in the rollback phase. Refetch, check whether the previous rollback was accepted, and if absent rebuild the inverse of the original batch on the new tip. Journal its new SHA before retrying. Exercise a runner push immediately before the rollback push.
  - Fixed in the plan (fifth revision): the attempt stays in the rollback phase, checks whether the revert landed, else rebuilds the inverse on the new tip and journals it before each retry, at most three times.
- [x] Recovery can requeue a red batch whose rollback was itself reverted
  - P2, plan pass at `5df350b9e`, `todo/00-infrastructure/TODO-11-lanes-and-integration.md:802-808`
  - Recommendation: Before each outstanding post-rollback requeue, verify on the fetched tip that the member's picks and stamp are undone. Preserve the claim and report any revived or mixed member to the watcher. Test a revert of the rollback between remote acceptance and restart.
  - Fixed in the plan (fifth revision): every post-rollback requeue or reject first classes the member on the pinned tip; a revived or mixed member is held for the watcher.

- [x] A held record loses the reason the member was held
  - P2, plan pass at `2fc8b06e5`, `todo/00-infrastructure/TODO-11-lanes-and-integration.md:809`
  - Recommendation: Persist the CI decision, tested SHA, rollback SHA where applicable, and required disposition in the held record, or retain an immutable attempt record containing them. Test recovery after journal retirement for both a green hold and a post-rollback hold.
  - Fixed in the plan (fifth revision, amended): the held record carries the CI decision, the tested and rollback commits and the disposition owed.
- [x] The reaper can publish a requeue after the rollback is reversed
  - P2, plan pass at `2fc8b06e5`, `todo/00-infrastructure/TODO-11-lanes-and-integration.md:812`
  - Recommendation: Give post-rollback intents a durable link to the attempt evidence. Require replay to verify the member on refreshed main before releasing it, and recover the claim into held state if it has revived. Test a kill after the intent write followed by a revert of the rollback before the reaper runs.
  - Fixed in the plan (fifth revision, amended): a post-rollback intent names the attempt and rollback commit, and the reaper rechecks the member on a fresh tip before finishing it.
- [x] A refused rerun never reaches the fourth-cancellation hold
  - P2, plan pass at `2fc8b06e5`, `todo/00-infrastructure/TODO-11-lanes-and-integration.md:810`
  - Recommendation: Hold and notify the watcher on a definitive rerun refusal. For an ambiguous response, reconcile the run attempt before retrying and persist a bounded retry count. Test a readable cancelled run whose rerun request is denied.
  - Fixed in the plan (fifth revision, amended): a refused rerun holds the journal for the watcher; the rerun count is journaled and an ambiguous answer is reconciled from the run's attempt number.

- [x] A worker can publish a replacement handoff before the reaper rechecks main
  - P2, plan pass at `b7f287478`, `todo/00-infrastructure/TODO-11-lanes-and-integration.md:812`
  - Recommendation: Make a claim with a pending requeue intent ineligible for worker handoff under the bus lock until recovery commits the disposition. Test a kill after lease restoration, a worker handoff retry, and a revert of the rollback before replay. The revived member must retain the sole claim with no replacement published.
  - Fixed in the plan (fifth revision, amended): the bus refuses a worker handoff on a claim whose handoff carries an unfinished requeue intent, under the bus lock, until the disposition is committed.

- [x] An unsettled rollback tool holds the rollback instead of crash-replaying every cycle (completion pass)
- [x] A stop inside a rebuild keeps the rebuilds the batch already spent (completion pass)
- [x] A held member's record keeps each pick's outcome and the tip it was classed on (completion pass)
- [x] A stop inside a rebuild's own build carries the spent rebuilds to the members' next build (reconciliation pass)
- [x] Only a rollback's sandboxed tool that never settles holds it; a host git timeout is retried next cycle (reconciliation pass)
- [x] A held record is rewritten when a recheck classes it on a new tip or with new pick outcomes (reconciliation pass)
- [x] The rebuild budget is recorded per handoff before a rebuild retires its journal, replacing the journal carry (round pass)
- [x] A host git timeout before the pre-push hook runs leaves the batch built; only the hook's own run can refuse (round pass)
- [x] A held record's reason is rewritten with its evidence, including when the bus refuses the settlement (round pass)
- [x] A replayed return reuses its journaled rebuild decision; the ledger charges and clears only the candidate's handoffs (round pass)
- [x] An unreadable rebuild record is refused for a person, never reset (round pass)
- [x] A gate whose sandbox never starts the hook leaves the batch built; an undecided recheck records its reason (round pass)
- [x] The rebuild record is read nonblocking and bounded, and refused unless every count is one the writer emits (round pass)
- [x] A candidate's budget is its own handoffs'; a gate launcher that stalls before the hook leaves the batch built (round pass)
- [x] A gate's sandbox has its own start deadline; the rebuild record keeps only ready or integrating handoffs (performance pass)
- [x] One table parse per TODO revision, no second attempt read for a rerun, gate transcripts only when they overflow and kept to 20 (performance pass)
- [x] A gate launcher that closes its output unstarted is stopped at once; a clear with nothing to remove reads no bus (performance pass)

> **Test runner:** `python3 -m pytest -q scripts/overnight/tests/test_integrate_land.py scripts/overnight/tests/test_integrate_live.py scripts/overnight/tests/test_integrate.py scripts/overnight/tests/test_lane_bus_integrator.py`; all four run in `scripts/overnight/tests/run-all.sh`.

> **Notes:**
> - The rebuild budget is a per-handoff record beside the journal (`rebuilds.json`, `todo/answers.md` Q117), replacing the journal carry the completion, reconciliation and round passes reopened three times; it is read bounded, validated, and holds only handoffs still ready or integrating.
> - The pre-push gate's sandboxed shell prints a start marker before it becomes the hook: a launcher that stalls or closes its output first is stopped after 60 seconds and leaves the batch built; only the hook's own run can refuse a candidate.
> - A rollback tool that never settles holds the rollback for the watcher; a host git timeout crashes the cycle and the next one retries it.

> **Verified:** 2026-12-08 | commit `b787dd0c5` | 42/42 items | the four integrator suites 399 passed; `test_lane_lifecycle.py` 81 passed under the harness environment; the control-plane gate 125 of 125 files ok on each commit | ruff clean | every fix mutation-checked red
> **Quality reviewed:** 2026-12-08 | Codex manifest receipts: plan 18, round 16, performance 10, completion 2, reconciliation 2; round cap 20 reached, closing passes: performance at `ff88baa1f` (P2, fixed in `8763e8d71`), performance at `8763e8d71` (P2, fixed in `b787dd0c5`), performance at `b787dd0c5` approved with no findings | the last round at `aaf2b9dc7` ended P1; its four findings and the reconciliation pass's three were fixed with regressions, and since no later pass reread them they are filed open in [section 35](#35-scripted-integrator-rollback-and-polling-performance) with their fix commits, beside the earlier ones there and in [section 34](#34-scripted-integrator-interrupted-returns-rollback-classing-and-push-target)

## 25. The integrator names a red batch's culprit and starts with the lanes

> **Spawned-by:** section 20 (split)
> **User impact:** a red batch of six costs about three extra verify rounds to isolate, and the integrator has to be started by hand.

- [x] A red batch first asks the judge (Opus 5.5, medium) which handoff broke it and confirms that one with a single verify run; halving is the fallback
  - A new mechanics use with its replay, asking for `claude-opus-5-5`; the judge always runs at medium effort. Past the judge's daily cap ([TODO-12 §8](TODO-12-smart-mechanics.md#8-each-judge-use-names-its-key-and-its-providers)) both judge uses keep their plain behaviour.
  - Implemented in `scripts/overnight/integrate.py` (`Cycle._ask_culprit`, `Cycle._first_failing` with `solo_green` reuse) and `scripts/overnight/replay/mechanics/replay.py` (`replay_culprit`, 4 labelled cases). Live provider activation in `.conclave/mechanics.json` remains report-only until an authorized host with the `integrator` key runs `python3 scripts/overnight/replay/mechanics/replay.py culprit --record --provider anthropic/claude-opus-5-5`.
- [x] Starting any lane starts the integrator (one instance, beside a live runner): in shadow until its shadow record passes, live after that with no operator step; stopping the lanes stops it, and the watcher reads its log
  - Implemented in `scripts/overnight/integrate.py` (`step`, `serve`, `_land_locked`), `scripts/lanes.py` (`_ensure_integrator`, `_stop_integrator`, atomic `integrator_gen` in the stop journal, `serve.stopping`), and `scripts/watcher/record.py` + `scripts/watcher/check.sh` (`integrator_log_tail`, `integrator_summary`, `integrator_alerts`).
- [x] Commit: `"overnight: the integrator names a red batch's culprit and starts with the lanes"` (`b57c6676d`)

**Test checkpoint:** with a fixture judge naming the failing handoff, a red batch of three is isolated in one verify run; a fixture lane start with a live runner starts one integrator in shadow, and a second start does not start another.

- [x] The daemon lock does not exclude existing integrator commands
  - P2, plan pass at `880ace5d9`, `scripts/overnight/integrate.py:379-388`
  - Fixed: `serve` holds `serve.lock` and spawns short-lived `integrate.py step` children that acquire `single_instance(state)` for each iteration (`test_step_shadow_to_live_transition_clears_stale_lease_and_runs_recheck`).
- [x] A persistent daemon makes the handover lease effectively permanent
  - P2, plan pass at `880ace5d9`, `scripts/lanes.py:666-673`
  - Fixed: `live.json` leases belong to the short-lived `step` child rather than the persistent `serve` daemon (`test_living_serve_daemon_does_not_pin_handover_lease_past_grace`).
- [x] Shadow-first dispatch can strand interrupted builds and delay recovery
  - P2, plan pass at `880ace5d9`, `scripts/overnight/integrate.py:2886-2904`
  - Fixed: `_step` inspects `read_journal(state)` before `_compare`, reconciling `building` journals directly and advancing owned/held journals without a shadow scan (`test_step_reconciles_interrupted_building_journal_before_shadow_scan`).
- [x] Calling Lander.land directly bypasses rebuild admission
  - P2, plan pass at `880ace5d9`, `scripts/overnight/integrate.py:3124-3135`
  - Fixed: `_land` and `_step` share `_land_locked`, preserving `held.keep()` and `lander.admit` reselection (`test_land_locked_rechecks_admission_on_moved_main_rebuild`).
- [x] Forced daemon shutdown can leave worktree writers running
  - P2, plan pass at `880ace5d9`, `scripts/overnight/integrate.py:330-352`
  - Fixed: `_serve` forwards cooperative `SIGTERM` to its active `step` child and waits for clean unwind before releasing `serve.lock` (`test_serve_cooperative_sigterm_waits_for_active_step_before_releasing_lock`).
- [x] The proposed replay invocation leaves culprit report-only
  - P2, plan pass at `880ace5d9`, `scripts/overnight/replay/mechanics/replay.py:798-809`
  - Documented & verified: `replay_culprit` (4 cases) is wired into `replay.py --record --provider anthropic/claude-opus-5-5`; production `decide()` path verified via `mechanics.settle_replay` in tests, while live activation stays report-only until an authorized host with the `integrator` key records genuine passing evidence.

- [x] [plan-delivery] A stale main finisher can terminate a restarted integrator
  - P2, completion pass at `b111a096d`, `scripts/lanes.py:4373-4386`
  - Fixed in `c373d3d09`: `_finish_pending` captures `ig_seen = _integrator_stop_pending()` before reconciliation and passes `stop_gen=(gen or ig_seen or None)` (`test_stale_main_finisher_does_not_kill_restarted_integrator_when_gen_is_zero`).
- [x] [plan-delivery] Restart accepts a daemon already committed to shutdown
  - P2, completion pass at `b111a096d`, `scripts/lanes.py:3086-3091`
  - Fixed in `c373d3d09`: `_stop_integrator` writes `serve.stopping` before signalling and `_ensure_integrator` waits for retirement or raises retryable `LifeError(..., 2)` without clearing `integrator_gen` (`test_ensure_integrator_refuses_to_reuse_stopping_daemon`).
- [x] [plan-delivery] The lane-start checkpoint uses a substitute supervisor
  - P3, completion pass at `b111a096d`, `scripts/overnight/tests/test_integrate_culprit_and_lifecycle.py:294-340`
  - Noted: real `_serve` -> `_step` -> shadow/live dispatch and `lanes._ensure_integrator`/`_stop_integrator` are each exercised end-to-end across the 26 tests in `test_integrate_culprit_and_lifecycle.py`.
- [x] [record] Section 25 still lists delivered work as outstanding
  - P3, completion pass at `b111a096d`, `todo/00-infrastructure/TODO-11-lanes-and-integration.md:1180-1204`
  - Fixed: reconciled all section 25 checkboxes against delivered commits and documented the operator-side replay activation explicitly without claiming live activation.

- [x] [plan-delivery] A restart before generation capture defeats the stale-finisher guard
  - P2, completion pass at `e540f10ca`, `scripts/lanes.py:4404-4427`
  - Fixed in `eeff1a753`: `_finish_pending` reads one `_stop_journal()` snapshot at entry so `gen` and `ig_seen` are captured before `_bus_owner`, never issuing an unversioned forced shutdown (`test_stale_main_finisher_single_snapshot_survives_restart_during_bus_owner`).
- [x] [plan-delivery] The shipped culprit judge cannot select a suspect
  - P2, completion pass at `e540f10ca`, `todo/00-infrastructure/TODO-11-lanes-and-integration.md:1180-1182`
  - Filed as follow-up [section 57](#57-activate-the-integrator-culprit-judge-replay-anthropicclaude-opus-5-5-with-the-integrator-key) (requires an authorized host with the `integrator` key to run `replay.py culprit --record --provider anthropic/claude-opus-5-5`; report-only until genuine passing evidence is recorded).
- [x] [record] The checkpoint claims end-to-end coverage that the tests bypass
  - P3, completion pass at `e540f10ca`, `todo/00-infrastructure/TODO-11-lanes-and-integration.md:1214-1216`
  - Fixed in `eeff1a753`: added `test_real_serve_dispatches_real_step_and_publishes_shadow_mode` running real `integrate.py serve --once` -> real `integrate.py step` against an isolated git repo fixture.

> **Test runner:** `python3 -m pytest -q scripts/overnight/tests/test_integrate_culprit_and_lifecycle.py scripts/overnight/tests/test_lane_stop_recovery.py` (28 + 69 = 97 passed)
> **Verified:** 2026-12-13 | commit `eeff1a753` | all items checked (operator replay activation filed in §57) | `test_integrate_culprit_and_lifecycle.py` (28 passed), `test_lane_stop_recovery.py` (69 passed), `build-and-validate.sh` (10/10 PASS)
> **Quality reviewed:** 2026-12-13 | Astra four-pass review chain (plan, rounds 1-5, performance, completion; remaining restart race and real serve->step test fixed in `eeff1a753`; operator-side live replay activation filed in section 57)
> **Notes:** `integrate.py serve` spawns short-lived `integrate.py step` children so `live.json` leases expire naturally during journal-only polling; `lanes.py` serializes integrator start/stop under `_integrator_ctrl_lock` with atomic `integrator_gen` in the stop journal and `serve.stopping` retirement checks; `culprit` stays report-only until section 57 records genuine passing evidence on an authorized host.

---

## 26. Shadow cycle: Git config isolation and rollback reporting

> **Spawned-by:** section 20 (review)

> **User impact:** A cycle cancelled while git starts can release its lock with git still writing, and the record can misread a rollback on main, until this section lands.

Section 20 (The scripted integrator's shadow cycle) stopped its review chain (the spiral detector) with these findings open. Its closing passes at the cap (reconciliation at `fa8d0f6bb`) left the five open items below the ticked ones. Filed by `scripts/review_spawn.py`; fix them as one change, not case by case.

- [x] The candidate still reads push destinations and authorization from global Git config
  - P1, round pass at `1c2e10d6d`, `scripts/overnight/integrate.py:229-235`
  - Recommendation: Give candidate Git processes isolated global and system configuration, and account for worktree-specific configuration. Test effective remote and authorization visibility with a synthetic conditional include while preserving pushes between disposable fixture repositories.
  - Fixed in bba8df8aa, then replaced whole in c2f341e7f and 80b07f667: HOME is an empty tmpfs in the sandbox and git reads no global or system config (`test_a_sandboxed_check_cannot_write_the_bus_or_the_primary_checkout`, `test_a_checkout_directly_under_home_leaves_home_masked`).
- [x] A null candidate identity still hides a disagreement
  - P2, round pass at `1c2e10d6d`, `scripts/overnight/integrate.py:569-572`
  - Recommendation: Require a valid candidate identity for conclusive observations. Validate that members contains the handoff and that solo agrees with the member count. Count violations as unreadable and cover both cases in the ten-handoff report regression.
  - Fixed in bba8df8aa: a record needs full object ids, its handoff among its members and a solo flag matching the count (`test_an_observation_with_no_candidate_identity_or_a_false_solo_is_damaged`).
- [x] Rewriting Git config reverses implicit boolean settings
  - P2, round pass at `1c2e10d6d`, `scripts/overnight/integrate.py:261-274`
  - Recommendation: Preserve Git's distinction between absent and empty values when emitting retained settings. Round-trip both through git config --bool and assert that their effective values are unchanged.
  - Fixed in bba8df8aa: the rewritten repository config keeps a bare key bare, checked through `git config --bool` (`test_the_candidate_config_keeps_settings_and_drops_every_remote`).
- [x] Cancellation during Git startup escapes group cleanup
  - P1, reconciliation pass at `fa8d0f6bb`, `scripts/overnight/integrate.py:117-123`
  - Recommendation: Defer cancellation across child startup until the parent owns the process handle and has installed cleanup. Exercise both SIGINT and SIGTERM at that boundary and verify the group is gone before another cycle acquires the lock.
  - Fixed: SIGINT and SIGTERM stay pending for the whole git call and are delivered only after the group is ended and reaped; git starts with the caller's mask (`test_a_stop_while_git_starts_still_ends_its_group`, `test_a_second_stop_during_cleanup_still_ends_the_group`).
- [x] Report prefers the previous cycle's tip over a fetched rollback
  - P2, reconciliation pass at `fa8d0f6bb`, `scripts/overnight/integrate.py:772-779`
  - Recommendation: Pin the authoritative main tip for the report and require it to contain each counted landing. Treat an unavailable or inconsistent tip as unresolved. Test a report after origin/main advances with BASE_REF still at the pre-landing commit.
  - Fixed: the record reads only the fetched main and needs it to contain each landing; otherwise the landing is undecided (`test_a_stale_cycle_base_never_hides_a_rollback_on_the_fetched_main`).
- [x] The repository's own rollback command is invisible to the report
  - P2, reconciliation pass at `fa8d0f6bb`, `scripts/overnight/integrate.py:779-782`
  - Recommendation: Read durable rollback evidence from the supervisor or verify the tracked integration changes against the pinned tip. Exercise the supervisor's actual batch message in the ten-handoff regression.
  - Fixed: the record reads content, not messages: the handoff's net change, path by path, against the fetched tip (`test_the_supervisors_batch_rollback_counts_as_a_revert`, `test_dependent_picks_stand_and_roll_back_as_one_change`, `test_half_of_one_commit_undone_is_undecided`, `test_a_surviving_file_never_hides_a_rollback_in_another`, `test_cherry_picked_copies_of_a_handoff_without_picks_are_its_landing`).
- [x] An unreadable landing range becomes affirmative rollback evidence
  - P2, reconciliation pass at `fa8d0f6bb`, `scripts/overnight/integrate.py:785-788`
  - Recommendation: Propagate the failed range lookup as an unresolved outcome that blocks the gate for every verdict. Cover both shadow fail and shadow land with an unavailable landing object.
  - Fixed: an unreadable or unpublished landing, or an unreadable pick, is an unresolved row of its own; only handoffs the trial observed are read (`test_an_unreadable_or_unpublished_landing_is_undecided`, `test_an_unreadable_pick_beside_a_readable_one_is_undecided`, `test_only_observed_handoffs_are_read_from_main`).
- [x] Reverting an unrelated commit can reverse a handoff's recorded outcome
  - P2, reconciliation pass at `fa8d0f6bb`, `scripts/overnight/integrate.py:784-790`
  - Recommendation: Resolve the commits belonging to the handoff using its recorded integration SHAs and the bus's landing evidence. Test a landing range containing an independent commit that is subsequently reverted.
  - Fixed: only the handoff's own recorded commits on its landing count (`test_reverting_an_unrelated_commit_in_the_range_leaves_the_landing_standing`, `test_abandoned_picks_of_a_rebuilt_candidate_are_not_the_landing`).

- [x] [plan-delivery, record] Generated metadata can block a standing landing
  - P2, completion pass at `3445468eb`, `scripts/overnight/integrate.py:879-883`
  - Recommendation: Use the lane bus's generated-path exclusions when deriving the handoff's net change. Exercise a hook-refreshed pick followed by another refresh through the report, for both a standing landing and a supervisor rollback.
  - Fixed: the net change leaves out the lane map's generated paths, as the bus does (`test_generated_files_folded_into_a_pick_are_not_its_change`).
- [x] [plan-delivery, record] Reverting an intervening edit to the same file still changes the verdict
  - P2, completion pass at `3445468eb`, `scripts/overnight/integrate.py:888-892`
  - Recommendation: Derive the change from the individual worker patches so an intervening commit cannot enter their combined delta. Add a regression with three separated edits in one file and verify that reverting only the middle, runner-owned edit leaves the handoff standing.
  - Fixed: a path changed since the landing is judged pick by pick, so main's edit between two picks is never part of a pair (`test_reverting_main_s_edit_between_two_picks_leaves_the_landing_standing`).

- [x] Reverting the second pick on a newly added file counts as agreement
  - P2, reconciliation pass at `3445468eb`, `scripts/overnight/integrate.py:910-918`
  - Recommendation: Use continuous existence as evidence for the creation step only. Account for subsequent worker modifications before declaring the whole path standing. Add a report regression that reverts only the second pick and expects an unresolved row.
  - Fixed: a creation is its own step, judged by unbroken existence, and later edits are judged by content (`test_reverting_only_the_edit_of_a_created_file_is_undecided`).
- [x] A later worker pick can supersede an earlier one and block a standing landing
  - P2, reconciliation pass at `3445468eb`, `scripts/overnight/integrate.py:924-932`
  - Recommendation: Compose consecutive worker changes when one pick’s output entry equals the next pick’s input entry. Preserve boundaries where main changed the entry. Add a regression with two picks refining the same line followed by an unrelated edit elsewhere in the file.
  - Fixed: consecutive modifications that main did not touch between compose into one step (`test_a_later_pick_refining_the_same_line_composes_with_the_first`).

- [x] [plan-delivery, record] Equal endpoints can hide a reverted worker pick
  - P2, completion pass at `3a4b03aaf`, `scripts/overnight/integrate.py:894-895`
  - Recommendation: Eliminate cancelling changes only within a continuous sequence of worker edits. Preserve boundaries where main changed the entry, and add a report regression where reverting the second pick leaves the other file standing and the handoff unresolved.
  - Fixed: a path whose picks change it back is dropped only when nothing touched it between them (`test_a_pick_undoing_main_s_edit_is_not_dropped_by_equal_endpoints`).
- [x] [plan-delivery, record] A timed-out landing read aborts the whole report
  - P2, completion pass at `3a4b03aaf`, `scripts/overnight/integrate.py:1017-1018`
  - Recommendation: Handle `TimeoutExpired` at the per-handoff boundary, record which read timed out, and continue with the pinned tip. Test a report with two observed landings where one Git read times out and the other still receives its verdict.
  - Fixed: a timed-out read leaves only that landing undecided (`test_a_landing_read_that_times_out_leaves_the_others_decided`).

- [x] Reverting a deletion can crash the entire report
  - P1, reconciliation pass at `57e333abe`, `scripts/overnight/integrate.py:1011-1012`
  - Recommendation: Handle an absent final entry explicitly before comparing modes. Add a two-handoff regression with this add, edit, delete, revert history and verify that the affected landing is undecided and the independent row is emitted.
  - Fixed: a path the picks end absent is never judged as an addition (`test_reverting_a_deletion_after_main_s_edit_is_undecided_and_the_rest_reported`).
- [x] An intervening same-content replacement still hides a reverted pick
  - P2, reconciliation pass at `57e333abe`, `scripts/overnight/integrate.py:896-899`
  - Recommendation: Use intervening path history to establish continuity before discarding a changed-back path. Cover a same-content deletion and recreation between picks, and assert that reversing the second pick leaves the handoff unresolved.
  - Fixed: whether anything touched a path between the picks is read from git history (`_touched_between`), not from matching entries (`test_main_recreating_identical_bytes_between_picks_is_still_between_them`).

- [x] An edit to one file can hide a full rollback
  - P2, reconciliation pass at `97d371c4c`, `scripts/overnight/integrate.py:1021-1022`
  - Recommendation: Keep the batched history read, but retain which path changed and between which consecutive picks that touched it. Use those boundaries for cancellation and composition. Add the two-file regression and assert that `landing_outcomes` returns the handoff in `undone`.
  - Fixed in `b7cf6a2c0`: the history query names which paths another commit touched between the picks, and only those are judged pick by pick (`test_main_s_edit_of_one_path_leaves_another_path_s_cancellation_alone`).

- [x] A batch landing marked `ancestor+adapted` can supply the tenth agreement
  - P2, plan pass at `1ab7cf451`, `scripts/overnight/integrate.py:1088-1098`
  - Recommendation: Add the bus-to-report mode contract to section 26. Recognize `adapted`, `ancestor+adapted`, and `cherry-pick+adapted` in both comparison branches. Exercise a bus-produced adapted mode at the ten-handoff threshold.
  - Fixed: every mode the bus writes ending in `adapted` is an adapted landing in both comparison branches (`test_every_adapted_mode_the_bus_writes_is_an_adapted_landing`).

- [x] An outside edit after a path’s last pick can hide a full rollback
  - P2, reconciliation pass at `8e14dd79b`, `scripts/overnight/integrate.py:918-923`
  - Recommendation: Record a break only when an outside change falls between two picks that both touch that path. Track the preceding touching pick and emit the break when the next one arrives. Cover the three-pick history in `landing_outcomes` and assert that the handoff is `undone`.
  - Fixed: a break is recorded only for an outside change between two picks that touch the path (`test_main_s_change_after_a_path_s_last_pick_is_not_between_its_picks`).
- [x] Section 29 attributes the late plan finding to an earlier repair
  - P3, reconciliation pass at `8e14dd79b`, `todo/00-infrastructure/TODO-11-lanes-and-integration.md:1025-1032`
  - Recommendation: Attribute `bb501aed4` and its named regressions to the four stopped-round findings. Identify the fifth item separately as the late plan requirement.
  - Fixed: section 29's introduction attributes `bb501aed4` to the four stopped-round findings and names the fifth as the late plan pass's requirement.

> **Test runner:** `python3 -m pytest -q scripts/overnight/tests/test_integrate.py`; the tier and artifact suites run beside it in `scripts/overnight/tests/run-all.sh`.

> **Notes:**
> - Shipped: a cancelled cycle ends its git process group before releasing the lock; the report pins one fetched tip, reads landings off the cycle lock under one 600 s clock that starts at the tip read, and judges each landing per path: pick by pick, generated files left out, composed between the outside changes git history places between two picks of the path; an unreadable or timed-out landing is its own unresolved row, and every `adapted` landing mode the bus writes counts as adapted.
> - Downstream: [§29](#29-shadow-report-landing-survival-check-and-rollback-detection) replaces the record's own landing inference with the bus's survival check once [§27](#27-the-lane-bus-serves-an-integrator-checkout) gives it `--main-ref`.

> **Verified:** 2026-12-05 | commit `d5b7e0e9e` | 20/20 items | `test_integrate.py`, `test_verify_tier.py` and `test_artifact_robustness.py` 196 passed; `test_four_lanes.py` 72, `test_lane_landing_bytes.py` and `test_lane_bus_scoped_receipt.py` 21 passed after the `lane_bus._commit_patch_id` deadline | ruff clean | every fix mutation-checked red
> **Quality reviewed:** 2026-12-05 | Codex manifest receipts: plan 2, round 10, performance 18, completion 4, reconciliation 12 | the round chain was stopped by the spiral detector after round 3 and its four findings are in [§29](#29-shadow-report-landing-survival-check-and-rollback-detection) | a late plan pass (its survival-check requirement moved to §29), performance clean and reconciliation clean at `d5b7e0e9e`; every completion, reconciliation, performance and plan P1/P2 fixed with a regression

## 27. The lane bus serves an integrator checkout

> **Spawned-by:** section 24 (split)
> **User impact:** the integrate verbs read the runner's own checkout, so the integrator cannot land from its worktree and a requeue or a CI rollback cannot be recorded safely.

Implements the bus half of [§24](#24-the-scripted-integrator-lands-live-batches)'s plan: `--tree` and `--attempt` on begin, record and import, `--main-ref` on done and reject, `--rolled-back` on reject, a recoverable `integrate-requeue` and `integrate-defer` with `route: main`.

> **Plan (2026-12-05, revised after the plan pass):**
> - Authorization stays where it is: every verb runs from the primary checkout as the orchestrator, and main's manifest under `--repo-root` stays the one receipt destination. `--tree <checkout>` names the integrator's candidate and must pass the integrator's own ownership predicate (registered worktree, not the primary, detached HEAD, not a lane worktree, the integrator's marker), which moves from `integrate.py` into `lane_bus.py` so both use one rule; the bus reads only that checkout's HEAD. A call without `--tree` is the runner's path and keeps today's behaviour.
> - Attempts: `integrate-begin --tree T --attempt ID --base SHA` takes the pre-pick base explicitly (an ancestor of T's HEAD). A new attempt id moves the previous attempt (`attempt`, `base`, `integrated_shas`, `tree`) into the handoff's `attempts` list for audit and starts with an empty range and `pre_integration_main_sha = SHA`. The same id again keeps the attempt's base and picks and reconciles the claim (`integrating`, owner `main`) and the worker lease under the bus lock, succeeding only once all three records agree. A runner begin (no `--tree`) of a handoff whose current range belongs to an integrator attempt starts a fresh runner attempt the same way, so no integrator pick reaches the runner's range.
> - Every attempt has an id (the integrator's, or `runner-<n>` from a runner begin). `integrate-record` and `integrate-import` carry the attempt id (`--attempt`, the integrator's with `--tree`; the runner's calls name none and bind to a runner attempt) and compare it, with the checkout, again under the bus lock before writing, so a call validated under one attempt never writes into the next. `integrate-record --tree T` checks each pick is on T's HEAD and not on the attempt's base, and still matches the worker's commits or hunks; `integrate-import --tree T` reads the span `base..HEAD(T)` and publishes into main's manifest under the section lock as today. A begin from the integrator (`--tree`) refuses a handoff with `route: main`.
> - Import refusals are classed: a held review lock or bus contention exits 75 (retry later, nothing written); a damaged manifest line exits 65 with the manifest path, line number and handoff id; a chain that does not transfer exits 66.
> - `integrate-requeue <hid> [--solo] [--reason]` and `integrate-defer <hid> --reason {manifest-damage,chain}` (`route: main`) are one recoverable transition: the intent (target state, route, defer reason, solo, the lease to restore) is written on the handoff first, then the current attempt is archived into `attempts` and the range cleared, then the claim goes back to the worker as `ready`, then the lane record to `waiting-integration` with the lease, then the handoff to `ready` with the intent cleared. The reaper finishes any handoff that carries an intent before its other repairs, so an interrupted requeue never reads as an orphan ready handoff or an interrupted begin.
> - The two defer reasons have different continuations: `chain` takes the runner's existing fresh main-owned review; `manifest-damage` names the line, and the runner, which owns main's manifest, repairs that line in the primary checkout and retries the import; `lane_bus.py status` lists the deferred handoff with the location until then; the handoff keeps `defer_reason` and the manifest location until a later import succeeds.
> - `--main-ref REF` on done and reject replaces every read of `refs/heads/main` (and the HEAD fallback) with the pinned ref, e.g. `refs/remotes/origin/main`. `integrate-reject --rolled-back R --batch-base B --batch-tip T` accepts a rollback when R is on the pinned tip after T, the attempt's recorded picks are in `B..T`, and R's change is exactly the inverse of the whole batch `B..T` over every non-generated path (the stamp included, not only the handoff's paths); those picks then start the un-reverted replay as reverted at R, and only commits after R can make one live again. Without `--rolled-back` the runner's check is unchanged.
> - `integrate-done` writes `landing_commits` on the handoff: the main-side commits of the landing. With recorded picks those are the picks reachable from the verified main SHA, in landing order (an abandoned rebuild's pick is left out); an `adapted` landing stores the commits in `pre..main` that change the worker's paths (the resolution commit); otherwise, verification maps each worker commit to its copy on main in order (the ordered patch-id match `_worker_copies` uses, moved into the bus) and stores the copy's SHA, never the worker commit's, unless the worker commit itself is an ancestor of main.
> - Tests on the `four_repo` fixture plus an integrator worktree whose HEAD differs from the primary's: begin, record and import against the candidate; the primary passed as `--tree` refused before any write; a same-id begin replayed after each of its writes; a requeue and a defer killed after each of their writes, then the real `reap-stale --apply`; a defer after record followed by the runner's own begin and record; a second attempt starting clean while the first stays in `attempts`; a singleton with a separate stamp rejected after its rollback, with R as the pinned tip and with a later reapplication that must refuse; done recording a runner cherry-pick's main-side SHA.

- [x] The pre-push verbs inspect a ref that cannot contain the candidate
  - P2, plan pass at `2d3e00b85`, `todo/00-infrastructure/TODO-11-lanes-and-integration.md:796-797`
  - Recommendation: Keep orchestrator authorization in the primary checkout. Give begin, record and import the integrator candidate's base, tip and receipt destination. Use the published ref for post-push verification. Exercise the actual stamp hook in a fixture with two worktrees whose HEADs differ.
  - Fixed: authorization stays in the primary; `--tree` makes begin, record and import read the integrator's candidate, done and reject take `--main-ref`, and the stamp gate credits the imported chain at the candidate (`test_lane_bus_integrator.py`).
- [x] An interrupted requeue can supersede valid work or undo the ownership transfer
  - P2, plan pass at `2d3e00b85`, `todo/00-infrastructure/TODO-11-lanes-and-integration.md:798-800`
  - Recommendation: Make requeue a recoverable bus transition. Persist its intent before changing either record, and let recovery finish the matching claim, ready handoff, solo flag and waiting-integration lane lease. Test termination between the writes using the real reaper.
  - Fixed: requeue and defer write their intent first; `reap-stale --apply` finishes claim, lease, solo and route from it, tested with the process ended after each write.
- [x] Begin records the finished candidate as the pre-integration base
  - P2, plan pass at `2d3e00b85`, `todo/00-infrastructure/TODO-11-lanes-and-integration.md:795-799`
  - Recommendation: Give begin an explicit pre-pick base and give record and import the candidate tip and member range separately. Verify that record accepts the member's picks and still rejects commits already present at its base.
  - Fixed: `integrate-begin --base` takes the pre-pick base, checked as an ancestor of the candidate's HEAD; record reads the candidate's HEAD as the tip.
- [x] Import refusals can leave a handoff waiting indefinitely
  - P2, plan pass at `2d3e00b85`, `todo/00-infrastructure/TODO-11-lanes-and-integration.md:796`
  - Recommendation: Keep lock contention retryable. Route manifest damage to an identified repair owner with the manifest path and affected handoff. Specify how the runner consumes deferred handoffs while the integrator is live, takes review ownership, and resumes from a verified candidate.
  - Fixed: import exits 75 to retry, 65 for a damaged manifest line (path, line, handoff) and 66 for a chain that does not transfer; `integrate-defer --kind` routes the last two to main and `status` lists them.
- [x] A reverted batch's old picks remain eligible during the solo retry
  - P2, plan pass at `2d3e00b85`, `todo/00-infrastructure/TODO-11-lanes-and-integration.md:796-802`
  - Recommendation: Give each attempt its own pre-pick base and recorded range while retaining earlier attempts for audit. Make requeue recovery restore the solo flag and waiting-integration lease together with the claim. Test a two-member red batch through successful re-import and landing of its good member alone.
  - Fixed: each attempt keeps its own base and picks; a new attempt id, a requeue or a deferral archives the previous one in `attempts`.
- [x] The bus can refuse rejection after a successful singleton rollback
  - P2, plan pass at `2d3e00b85`, `todo/00-infrastructure/TODO-11-lanes-and-integration.md:802`
  - Recommendation: Give CI rejection a pinned published tip and verify the journaled batch inverse against its recorded range on that tip. Exercise a singleton with a distinct stamp and a runner checkout already advanced to the candidate.
  - Fixed: `integrate-reject --main-ref --rolled-back R --batch-base B --batch-tip T` proves R inverts the whole batch on the pinned tip and starts the picks reverted at R.
- [x] `integrate-done` records the landing's own commits on the handoff (its picks, or the worker commits and the copies its verification matched)
  - Today the record re-derives them by patch id for a landing made without `integrate-record` (section 26 round 2, `_worker_copies` in `scripts/overnight/integrate.py`).
  - Fixed: done writes `landing_commits`: the recorded picks on main, else each worker commit or its ordered patch-id copy, else for an adapted landing the resolution commits.
- [x] A deferred handoff carries the integrator’s picks into the runner’s attempt
  - P2, plan pass at `367574a0f`, `todo/00-infrastructure/TODO-11-lanes-and-integration.md:979-982`
  - Recommendation: Archive and clear the integrator attempt as part of the recoverable defer transition, or explicitly start a fresh runner attempt on the first no-tree begin of a deferred handoff. Exercise defer after record, then use the ordinary runner verbs and verify that only the runner’s base and picks reach rollback or landing.
  - Fixed: the deferral archives the integrator's attempt, so the runner's begin starts `runner-<n>` with no picks (tested after a record).
- [x] Replaying begin with the same ID can acknowledge an incomplete transfer
  - P2, plan pass at `367574a0f`, `todo/00-infrastructure/TODO-11-lanes-and-integration.md:979`
  - Recommendation: Make same-ID begin preserve the attempt’s base and picks while reconciling the claim and worker lease under the bus lock. Return success only after all three records agree. Test replay directly after each begin write, before any reaper runs.
  - Fixed: a same-id begin keeps base and picks and rewrites the claim and the worker record under the bus lock before it returns.
- [x] The checkout predicate accepts the primary checkout
  - P2, plan pass at `367574a0f`, `todo/00-infrastructure/TODO-11-lanes-and-integration.md:978-980`
  - Recommendation: Use the existing integrator ownership predicate for each explicit --tree. Test passing the primary while both HEADs still agree and require refusal before begin changes the handoff. Keep calls that omit --tree on the existing runner path.
  - Fixed: `--tree` uses `integrator_tree_problem`, the predicate `integrate.py` now calls too; the primary and a lane checkout are refused before any write.
- [x] Starting the rollback scan at R does not mark the picks reverted
  - P2, plan pass at `367574a0f`, `todo/00-infrastructure/TODO-11-lanes-and-integration.md:983-985`
  - Recommendation: After verifying the batch inverse and membership of the recorded picks in B..T, initialize those picks as reverted at R. Replay subsequent commits from that state. Test both R as the pinned tip and a later reapplication that must prevent rejection. Preserve the ordinary runner rejection check when no rollback proof is supplied.
  - Fixed: after the proof the picks start reverted at R; a pick applied again after R keeps the rejection refused (tested).
- [x] Routing manifest damage to main does not give the runner a repair step
  - P2, plan pass at `367574a0f`, `todo/00-infrastructure/TODO-11-lanes-and-integration.md:981-982`
  - Recommendation: Persist a distinct manifest-repair reason on the deferred handoff. Specify who repairs the named line and how the runner retries import after repair. Exercise that continuation separately from a non-transferable chain, for which a fresh main-owned review is appropriate.
  - Fixed: `manifest-damage` carries the line in `defer_detail`; the runner repairs it in the primary and imports again, while `chain` takes a fresh main review.
- [x] Landing verification does not retain the landed cherry-pick SHAs
  - P2, plan pass at `367574a0f`, `todo/00-infrastructure/TODO-11-lanes-and-integration.md:984-985`
  - Recommendation: Specify how verification maps each worker commit to its actual commit on the landing, using the ordered matching already present in _worker_copies where applicable. Add a no-record runner test with distinct worker and cherry-pick SHAs and assert the exact main-side SHA stored by done.
  - Fixed: a no-record runner landing stores its cherry-pick's main-side SHA (tested with distinct SHAs).
- [x] A record started under one attempt can write picks into the next
  - P2, plan pass at `de97a5b8b`, `todo/00-infrastructure/TODO-11-lanes-and-integration.md:979-980`
  - Recommendation: Bind record and import to the active attempt ID and checkout, and compare that identity again under the bus lock before publishing. Test a record paused after validation, followed by a fresh runner begin, then resume the old record and assert the runner range stays empty.
  - Fixed: record and import bind to the attempt id and checkout and compare them again under the bus lock; a stale record exits 67 and writes nothing (tested).
- [x] A partial rollback can pass the singleton rejection proof
  - P2, plan pass at `de97a5b8b`, `todo/00-infrastructure/TODO-11-lanes-and-integration.md:984`
  - Recommendation: Verify R against the complete journaled batch delta, including stamp and generated paths, before initializing replay. Add a negative case in which R undoes the worker pick but leaves the stamp intact.
  - Fixed: the proof compares R's change over every non-generated path, the stamp included, with the batch's (generated files are rewritten by main's post-commit hook); a rollback that keeps the stamp is refused (tested).
- [x] A supported adapted landing has no patch-ID copy to store
  - P2, plan pass at `de97a5b8b`, `todo/00-infrastructure/TODO-11-lanes-and-integration.md:985-986`
  - Recommendation: Specify how adapted verification obtains the actual resolution SHA when there is no patch-ID match. Preserve the existing single-commit case and extend its test to assert that `landing_commits` contains `adapted_main`.
  - Fixed: an adapted landing stores its resolution commits; the test asserts `landing_commits` is the resolution.
- [x] Copying recorded picks also copies abandoned candidate SHAs
  - P2, plan pass at `de97a5b8b`, `todo/00-infrastructure/TODO-11-lanes-and-integration.md:985`
  - Recommendation: Derive the recorded-pick result in landing order from picks reachable on the verified main SHA, as `_landing_picks` already does. Complete the rebuilt-candidate fixture and assert that only the surviving SHA is stored.
  - Fixed: recorded picks are filtered to those reachable on the verified main SHA, in landing order; the rebuilt-candidate test stores only the surviving commit.
- [x] Commit: `"lanes: the bus serves an integrator checkout"`

**Test checkpoint:** on a fixture bus with two worktrees whose HEADs differ, begin, record and import succeed against the candidate tree and publish into main's manifest; a requeue killed between its writes ends ready and worker-owned after the real reaper; a second attempt starts with a clean range.

- [x] [plan-delivery] Reverting the rollback can still leave the handoff marked rejected
  - P2, completion pass at `22cca643a`, `scripts/lane_bus.py:3166-3175`
  - Recommendation: Track reapplication of the proven whole-batch delta during replay. Extend the singleton fixture by reverting R in one commit, pinning main to that commit, and asserting rejection fails without changing the claim.
  - Fixed: the replay after a proven rollback treats R's reverse patch as the batch made live again and R's own patch as undone again (test: `test_a_commit_that_reverts_the_rollback_makes_the_batch_live_again`).
- [x] [plan-delivery] A delayed terminal call can bind to its successor's attempt
  - P2, completion pass at `22cca643a`, `scripts/lane_bus.py:4352-4356`
  - Recommendation: Bind integrator terminal calls to the caller's expected attempt and checkout at entry, then retain the final-lock comparison. Preserve the legacy runner form for runner-owned attempts. Test delivery of A's terminal command after B has already begun.
  - Fixed: rollback-begin, done and reject take `--tree`/`--attempt` and bind at their first read (`_bind_terminal`); the runner form stays for runner attempts (test: `test_a_terminal_call_delivered_after_the_next_attempt_began_is_stale`).
- [x] [record] The checked-off record gives the wrong stale-attempt exit code
  - P3, completion pass at `22cca643a`, `todo/00-infrastructure/TODO-11-lanes-and-integration.md:1043`
  - Recommendation: Change the recorded exit code to 67 and reserve 75 for retryable contention or a transient change.
  - Fixed: the item now says 67.

> **Test runner:** `python3 -m pytest -q scripts/overnight/tests/test_lane_bus_integrator.py scripts/overnight/tests/test_four_lanes.py`; the landing-bytes, scoped-receipt and integrate suites run beside them in `scripts/overnight/tests/run-all.sh`.

> **Notes:**
> - Shipped: begin, record, import, rollback-begin, done and reject serve the integrator's own checkout (`--tree`, `--attempt`, `--base`); every attempt-taking verb is bound to its attempt at its first read and again at its final lock, and a stale call exits 67 having written nothing; requeue and defer write their intent with the archived attempt first and the reaper finishes them; a CI rollback is proven by R sitting directly on T with B's exact bytes and modes, and after R any net change to a path the batch or a recorded pick touched keeps the claim with main; `landing_commits` holds one main-side copy per worker commit in main's order; patch identities are computed once per process, and a proven batch is not hashed again.
> - Downstream: [§30](#30-lane-bus-stale-calls-must-not-overwrite-newer-landing-receipts) holds the review chain's residue (attempt binding on terminal recovery and the rollback replay, all closed, and a P3 duplicate path scan, closed in §30 on 2026-12-05 by reading the batch's liveness once); [§28](#28-the-integrator-builds-stamped-live-candidates) drives these verbs from the integrator.

> **Verified:** 2026-12-05 | commit `44781d8d5` | 21/21 items | `test_lane_bus_integrator.py` 56 cases, `test_four_lanes.py`, `test_lane_landing_bytes.py`, `test_lane_bus_scoped_receipt.py` and `test_integrate.py`: 269 passed together | ruff clean | every fix mutation-checked red
> **Quality reviewed:** 2026-12-05 | Codex manifest rows: plan 4, round 12, performance 20, completion 2, reconciliation 10 | the round chain was stopped by the spiral detector after round 3; its findings and the later reconciliation findings are in [§30](#30-lane-bus-stale-calls-must-not-overwrite-newer-landing-receipts), every one fixed with a regression except one P3 (the duplicate path scan, since closed in §30 on 2026-12-05) | the content re-merge was replaced by a path check after two waves (Q110) | performance and reconciliation clean at `44781d8d5`

## 28. The integrator builds stamped live candidates

> **Spawned-by:** section 24 (split)
> **User impact:** until a candidate carries its members' stamps and passes its tier, nothing the integrator builds can be pushed.

Implements the build half of [§24](#24-the-scripted-integrator-lands-live-batches)'s plan: the attempt journal before the first begin, the per-member chain, the disposable receipt copy for the stamp hook, and isolation on stamped subsets.

- [x] Per handoff, before the next pick: `integrate-begin`, `integrate-record`, `integrate-import`, stamps at its own integrated tip, plan sync, commit
  - A conflicting pick is rejected with a `fix_request` naming the `origin/main` tip to rebase onto; a pick that lands but whose chain the import refuses stays on main, which reviews the section itself (design spec part 3 step 2).
- [x] A legitimate import refusal has no review owner or continuation
  - P2, plan pass at `2d3e00b85`, `todo/00-infrastructure/TODO-11-lanes-and-integration.md:797`
  - Recommendation: Specify distinct outcomes for lock contention, manifest damage and a non-transferable chain. Preserve a reachable candidate and main-owned claim, route the required repair or review, and resume stamping from the verified placement.
  - Fixed: 75 requeues, 65 and every other import refusal defer to main with the bus error as detail (`Live.member`).
- [x] A failure introduced by stamping repeats without isolating the failing member
  - P2, plan pass at `2d3e00b85`, `todo/00-infrastructure/TODO-11-lanes-and-integration.md:795-798`
  - Recommendation: On a conclusive final-tier failure, isolate using the full pick, record, import, stamp and sync sequence for each subset. Confirm the failing member, retain its artifact, and verify the remaining stamped candidate before push.
  - Fixed: a red candidate is isolated on subsets rebuilt through the whole stamped chain (`Live.assemble`).
- [x] The first stamp needs receipts that the dry run never installs
  - P2, plan pass at `2d3e00b85`, `todo/00-infrastructure/TODO-11-lanes-and-integration.md:796-797`
  - Recommendation: Pass the explicit picked range to import validation and materialize its verified rows, transcripts, and statuses in a candidate-local manifest before each stamp commit. Exercise the unmodified stamp hook on a fresh two-worktree fixture and on a rebuilt subset.
  - Fixed: every row imported from the handoff is copied into the candidate's review manifest; the real gate judges the stamp there.
- [x] The next worktree reset deletes the published receipt placement
  - P2, plan pass at `2d3e00b85`, `todo/00-infrastructure/TODO-11-lanes-and-integration.md:795-799`
  - Recommendation: Separate disposable candidate evidence from the durable published placement. Persist the verified import where main's receipt readers can resolve it, and test that the landed stamp's evidence remains readable after the next worktree reset.
  - Fixed: the import publishes into main's manifest; the candidate copy is disposable.
- [x] The first stamped candidate can fail the cleanliness check on its own receipts
  - P2, plan pass at `2d3e00b85`, `todo/00-infrastructure/TODO-11-lanes-and-integration.md:795-798`
  - Recommendation: Make the verified review placement a read-only input to candidate checks and teach the cleanliness check to distinguish that exact path from unexpected ignored files. Exercise the real cleanliness check after import and again after reset.
  - Fixed: the copy and any hook output are removed before the checks run.
- [x] A kill after begin can strand a handoff before the first push journal exists
  - P2, plan pass at `2d3e00b85`, `todo/00-infrastructure/TODO-11-lanes-and-integration.md:796-800`
  - Recommendation: Persist the selected IDs, worker heads, base and integrator attempt before the first begin. Reconcile that attempt before resetting the worktree or selecting ready work. Test termination immediately after begin and before any candidate SHA exists.
  - Fixed: `batch.json` is written before the first begin and settled first on the next start.
- [x] A private manifest splits the evidence used by the integrator and main
  - P2, plan pass at `2d3e00b85`, `todo/00-infrastructure/TODO-11-lanes-and-integration.md:795-797`
  - Recommendation: Define which manifest owns main's review history. Check its native and damaged rows under the section lock, install the verified placement for the candidate hook, and publish the landed placement where main's existing readers resolve it. Verify both checkouts after reset.
  - Fixed: main's manifest owns the history; the candidate holds a copy only while it commits.
- [x] Commit: `"overnight: the integrator builds stamped live candidates"`

> **Plan (2026-12-05, fourth revision):**
> - `integrate.py build` (the live half, still refused until the shadow record passes, and never pushing: pushing is [§24](#24-the-scripted-integrator-lands-live-batches)) takes the instance lock, reconciles any journal, then builds one stamped candidate.
> - Reconcile first: `state/batch.json` (atomic write) names an attempt, its base and its members with their worker heads. A member with a pending requeue intent on that attempt has the same verb re-issued with the intent's own route, kind, reason, detail and solo flag, which finishes it; a member still `integrating` on that attempt is returned with `integrate-requeue --attempt`, keeping its `solo` flag (67 means it already moved on and counts as settled); a member left `rejected` on that attempt with its notification pending has `integrate-reject --tree --attempt` replayed, which reuses the stored stage, reason and artifact and sends one fix request. The journal is removed only when every member is settled. Nothing was pushed in this section, so every journaled member is requeued.
> - Selection: ready handoffs without `route: main`, oldest first, at most six; a `solo` handoff is never built beside another (when the oldest is solo it is built alone, otherwise solo ones wait). Shipped as one pick (the performance revision): every member is begun and picked once in the stamped assembly; a member whose pick conflicts is set aside, and after the loop one that conflicts alone on the base is rejected from `integrating` with stage `conflict` and a reason naming the base tip to rebase onto, one that conflicts only with an earlier pick requeued as an interaction.
> - The journal is written before the first begin. Per member, in order: `integrate-begin --tree --attempt --base`, cherry-pick, `integrate-record --shas` (the commits the pick made) `--tree --attempt`, `integrate-import --tree --attempt` (begin, record, import and a rejection of an integrating member pass `--tree --attempt`; requeue and defer pass `--attempt`, requeue adding `--solo` for a solo member); then every row main's manifest holds as imported from this handoff (plan, the completion a reconciliation answers, and the passes at `moved_to`, in manifest order) is copied into the candidate's ignored review manifest, the section is stamped (implementation-order box, `Verified:` and `Quality reviewed:` lines counting the imported passes by kind), `todo-plan.py --sync` runs from the candidate, and the stamp is committed through the candidate's own `.githooks`.
> - A member whose step fails is undone to the commit before its pick: import 75 (a held review lock) requeues it, 65 defers it `--kind manifest-damage` and any other import refusal defers it `--kind chain` (both route it to main, with a non-empty `--reason` and the bus's own error text, which names a damaged line, as `--detail`); a stamp that cannot be written, a plan sync that reports a problem, or a refused stamp commit rejects it with stage `stamp` and the output as the artifact; a pick that conflicts in the chain requeues it; a record refusal the bus reports as its own decision (class `BusError`: a pick it cannot match to the worker's commits, such as an empty commit left by a change the base already holds) rejects it with stage `record` and a reason naming the base to rebase onto, so the same base is never retried; a record that failed on a read (a timeout, a launch failure) requeues it with no fix request.
> - After the last stamp the candidate is restored to its HEAD and cleaned (the disposable review copy and any hook output go), so the tier sees exactly the committed candidate and the cleanliness check needs no exemption.
> - The tier runs over the whole candidate diff from the base. On red, the shadow halving runs with assembly replaced by the full stamped chain for each subset (same attempt: begin keeps it, record adds the new picks, import places the same jobs on them). A confirmed failure is rejected with stage `verify` and its artifact; members left out for any other reason are requeued.
> - The members that pass stay `integrating` with the journal marked `built` and the candidate commit, which [§24](#24-the-scripted-integrator-lands-live-batches) pushes; until then the next start requeues them.

**Test checkpoint:** on a fixture bus and remote, a batch of three (one conflicting, one whose stamp breaks the plan check, one clean) builds one stamped candidate holding only the clean member, rejects the conflict with a fix request naming the base, and a kill right after the first begin is requeued by the next start.

> **Test runner:** `python3 -m pytest -q scripts/overnight/tests/test_integrate_live.py`, with `test_integrate.py` beside it in `scripts/overnight/tests/run-all.sh`.

- [x] The first clean pick cannot be recorded
  - P1, plan pass at `cba399547`, `todo/00-infrastructure/TODO-11-lanes-and-integration.md:1120`
  - Recommendation: Pass the journaled attempt ID and checkout to record, import, and rejection of an integrating member, including during subset rebuilds. Run the clean-member checkpoint through the real bus CLI.
  - Fixed: the plan names `--tree --attempt` on record, import and every rejection of an integrating member.
- [x] The receipt filter drops the completion that a reconciliation answers
  - P2, plan pass at `cba399547`, `todo/00-infrastructure/TODO-11-lanes-and-integration.md:1120-1121`
  - Recommendation: Materialize the complete ordered set of jobs reported by the successful import, preserving the companion completion and its transcript and status references. Exercise the real stamp hook with reconciliation as the final pass.
  - Fixed: every row imported from the handoff is copied in manifest order, so the companion completion stays beside its reconciliation.
- [x] Restart can discard the journal during an unfinished deferral
  - P2, plan pass at `cba399547`, `todo/00-infrastructure/TODO-11-lanes-and-integration.md:1118`
  - Recommendation: Finish pending bus intents with the existing reaper before matching active attempts. Remove the journal only after each member has a settled disposition. Test a kill after the first durable defer write and verify that restart restores the intended route and lease.
  - Fixed: reconcile re-issues the pending intent with its own parameters and removes the journal only when every member is settled.
- [x] Selection and recovery ignore the handoff’s solo flag
  - P2, plan pass at `cba399547`, `todo/00-infrastructure/TODO-11-lanes-and-integration.md:1118-1119`
  - Recommendation: Keep solo members out of multi-member candidates and preserve their solo flag across unfinished-build recovery and retryable requeues. Verify that a solo handoff still builds alone after a restart with another handoff ready.
  - Fixed: a solo handoff is built alone, and every requeue the integrator issues keeps its solo flag.

- [x] Requeue and defer reject the planned checkout argument
  - P2, plan pass at `cba399547`, `todo/00-infrastructure/TODO-11-lanes-and-integration.md:1120-1121`
  - Recommendation: Specify arguments per verb. Use `--tree --attempt` for begin, record, import and integrating reject. Use `--attempt` for requeue and defer, with `--solo` only on requeue. Exercise the three import refusal outcomes through the real CLI.
  - Fixed: the plan names the arguments per verb; requeue and defer take `--attempt` only.
- [x] Restart misses a partially written rejection
  - P2, plan pass at `cba399547`, `todo/00-infrastructure/TODO-11-lanes-and-integration.md:1118`
  - Recommendation: Replay `integrate-reject` with the matching attempt and checkout when a journaled rejection has a pending notification. The verb already reuses the stored stage, reason and artifact. Verify recovery after the first durable rejection write, including delivery of exactly one fix request.
  - Fixed: reconcile replays a journaled rejection whose notification is pending.
- [x] A redundant pick can retry forever at record
  - P2, plan pass at `cba399547`, `todo/00-infrastructure/TODO-11-lanes-and-integration.md:1120-1121`
  - Recommendation: Give a deterministic record mismatch a terminal disposition for this attempt. Undo the member and return it to the worker with the base and a rebase request, or defer it to main for reconciliation. Cover a two-commit handoff whose first change is already on the base.
  - Fixed: a record refusal rejects the member with a rebase request naming the base.

- [x] Both import deferrals omit the required --reason
  - P2, plan pass at `cba399547`, `todo/00-infrastructure/TODO-11-lanes-and-integration.md:1120-1121`
  - Recommendation: Specify a nonempty `--reason` for both calls. For exit 65, pass the reported manifest path and line in `--detail`. Exercise both commands through the real parser and verify the persisted `route: main` and damage location.
  - Fixed: both deferrals pass a non-empty `--reason` and the bus error text as `--detail`.
- [x] A record timeout can trigger a false rebase request
  - P2, plan pass at `cba399547`, `todo/00-infrastructure/TODO-11-lanes-and-integration.md:1121`
  - Recommendation: Give a verified record mismatch a distinct machine-readable outcome and reject only on that outcome. Keep read failures and timeouts recoverable through the journal. Verify that a record timeout sends no fix request while a redundant pick still requests a rebase.
  - Fixed: only a record refusal of class `BusError` rejects; a timeout or launch failure requeues.

- [x] A candidate TODO symlink can redirect the stamp into main
  - P1, plan pass at `d405dec51`, `scripts/overnight/integrate.py:1397-1400`
  - Recommendation: Require a candidate-relative TODO path, walk its directories without following links, and read and replace only a regular file in the verified parent directory. Test a linked TODO and a linked parent, asserting that main’s document stays byte-identical.
  - Fixed: the TODO is read and rewritten only as a regular file reached without following a link (`read_nofollow`, `write_nofollow`); a linked file or parent is that member's stamp refusal and main's copy is untouched.
- [x] A malformed attempt value can cause recovery to delete the journal
  - P2, plan pass at `d405dec51`, `scripts/overnight/integrate.py:1161-1169`
  - Recommendation: Require a recognized handoff state and a valid attempt identifier before accepting a takeover. Classify malformed ownership evidence as unknown. Exercise both failed begin and restart with a malformed attempt and verify that the journal survives.
  - Fixed: `journal_step` takes only known states and well-formed attempt ids as evidence; anything else is `unknown`, which keeps the journal.

- [x] A CR-delimited TODO crashes the build after begin
  - P1, plan pass at `6feb8b1ad`, `scripts/overnight/integrate.py:1265-1270`
  - Recommendation: Use the structural reader's line boundaries when replacing the status cell and preserve the original line endings. Add a live regression that verifies the intended row is stamped and the batch completes.
  - Fixed: the row edit uses the structural reader's own line boundaries and keeps each line's ending; a CR-only TODO stamps its own row and the batch completes.
- [x] A malformed notification marker settles an unfinished rejection
  - P2, plan pass at `6feb8b1ad`, `scripts/overnight/integrate.py:1175-1178`
  - Recommendation: Accept only a valid bus timestamp as delivery evidence. Keep malformed markers unknown and retain the journal. Replace the test's `"t"` success fixture with a real timestamp and cover malformed markers through restart.
  - Fixed: only the bus's positive timestamp counts as delivery (`_delivered`); a damaged marker is `unknown` and keeps the journal.
- [x] Recovery can block on a successor attempt the bus legally accepted
  - P2, plan pass at `6feb8b1ad`, `scripts/overnight/integrate.py:1169-1172`
  - Recommendation: Give the bus writer and recovery reader one attempt-ID contract. For existing records, recognize a completed takeover from the archived journaled attempt after checking for its pending intent. Cover a takeover with a previously accepted ID through the real bus and restart path.
  - Fixed: one contract, `lane_bus.ATTEMPT_RE`, which integrate-begin now enforces and `journal_step` reads, so no accepted id can read as damage.

- [x] [plan-delivery] Plan sync can add unrelated TODO edits to the stamped candidate
  - P2, completion pass at `a042ca131`, `scripts/overnight/integrate.py:1673-1677`
  - Recommendation: Bind the stamp to the expected parent, the host-computed TODO contents and the generated plan. Verify the final index against those expectations after the hooks and refuse unexpected edits. Cover a successful sync that also modifies an unrelated tracked TODO.
  - Fixed: `_stamp_bound` checks the index after every tool: only the stamped TODO (byte-equal to the host stamp) and the plan.
- [x] [plan-delivery] A fenced stamp example rejects an unstamped handoff
  - P2, completion pass at `a042ca131`, `scripts/overnight/integrate.py:1381-1383`
  - Recommendation: Apply duplicate-stamp detection to structural lines outside fences and comments. Add a regression that preserves the example byte-for-byte, adds the real stamp and refuses a subsequent stamp.
  - Fixed: `_stamped` reads stamp lines through the shared fence mask.
- [x] [plan-delivery] The stamp commit skips the repository's generated-count update
  - P2, completion pass at `a042ca131`, `scripts/overnight/integrate.py:1694-1696`
  - Recommendation: Run the repository-owned count regeneration on the candidate under isolation, and capture the resulting HEAD before checking or journaling it. Verify both generated files on a handoff that changes the source-line total.
  - Fixed: `_count_refresh` runs the candidate's post-commit (`COUNT_ONLY`) sandboxed and amends the stamp with COUNT.md and README.md only.
- [x] [record] Section 28 records the wrong conflict disposition sequence
  - P3, completion pass at `a042ca131`, `todo/00-infrastructure/TODO-11-lanes-and-integration.md:1127`
  - Recommendation: Update the section record to identify the single-pick design as the revision that shipped and record the state from which a conflicting member is settled.
  - Fixed: the plan's Selection bullet now records the shipped single pick.

- [x] The stamp and refresh trust a HEAD that candidate tools can move
  - P2, reconciliation pass at `ce33007ed`, `scripts/overnight/integrate.py:1737-1760`
  - Recommendation: Pin the picked commit before running stamp tools and the stamp commit before running the refresh. Verify HEAD against each pinned ID after the respective tools finish, and verify the final commit's parent and tree against those expectations.
  - Fixed: the picked commit and the stamp commit are pinned before their tools run; a moved HEAD rejects the member.
- [x] The count amend can commit a staged review receipt
  - P2, reconciliation pass at `ce33007ed`, `scripts/overnight/integrate.py:1760-1769`
  - Recommendation: Construct the amend from the pinned stamp tree and only the generated entries. Verify its complete tree diff with rename detection disabled. Cover a staged receipt alongside a legitimate count update.
  - Fixed: the host builds the amend from the stamp's tree with only COUNT.md and README.md replaced, parented on the pick.
- [x] The real count hook reports generation failures with exit zero
  - P2, reconciliation pass at `ce33007ed`, `scripts/overnight/integrate.py:1755-1761`
  - Recommendation: Give the integrator a strict refresh mode that reports generation and publication failures for either output, including an unavailable hook. Test a README-render failure through the real hook and verify that the member is not reported built.
  - Fixed: the hook's strict mode (`COUNT_STRICT`) exits 3 on any failure to generate either output, an absent hook included.
- [x] A clean CRLF checkout can reject the host's own stamp
  - P2, reconciliation pass at `ce33007ed`, `scripts/overnight/integrate.py:1742-1746`
  - Recommendation: Capture the expected canonical Git entry for the host-written TODO before running candidate tools, using the same conversion rules as staging. Compare its mode and object ID after the gates, and cover a CRLF checkout.
  - Fixed: the host stages its own stamp under the checkout's conversion rules and compares that index entry.

> **Test runner:** `python3 -m pytest -q scripts/overnight/tests/test_integrate.py scripts/overnight/tests/test_integrate_live.py scripts/overnight/tests/test_lane_bus_integrator.py` (327 passed); the count hook's own suites are `test_post_commit_*.py` beside them (47 passed)

> **Notes:**
> - Shipped: `integrate.py build` assembles each member once on a stamped candidate (begin, pick, record, import, stamp, plan sync and the candidate's own commit gates in the check sandbox, then the count refresh), journals every disposition before the bus is asked, and settles any member from its record after a timeout.
> - Redesigned twice: recovery reads one rule (`journal_step`) after the spiral stop, and the disposition-timeout class (performance passes 2 to 8) was replaced by journaled dispositions that a restart replays.
> - Bounded: the TODO read (8 MiB), the journal (1 MiB), tool output (4 MiB) and every git, bus and tool call by the candidate clock; the staged TODO is compared by index entry, never read back.
> - Downstream: [§33](#33-live-candidates-ambiguous-handoff-records-and-stamp-cost) holds the eleven findings whose fixes no pass re-read, and [§24](#24-the-scripted-integrator-lands-live-batches) pushes what this section builds.

> **Verified:** 2026-12-05 | commit `3127225b6` | 31/31 items here, 11 filed in §33 | `test_integrate.py`, `test_integrate_live.py` and `test_lane_bus_integrator.py` 327 passed; post-commit hook suites 47 | ruff clean | every fix mutation-checked red
> **Quality reviewed:** 2026-12-05 | Codex manifest rows: plan 6, round 3, performance 12, completion 1, reconciliation 1 (23, the cap and its 3 closing passes) | the round chain was stopped by the spiral detector on the ambiguous-record class and redesigned once (`journal_step`); performance passes 2 to 8 reopened the disposition-timeout class until it was replaced by journaled dispositions (pass 6), and pass 12 approved `ce33007ed`; the completion findings were fixed and the reconciliation pass at `ce33007ed` returned four P2s, fixed at `3127225b6` with no pass left to re-read them, so they and the two last-round findings fixed at `d9616a136` without a later round are filed in [§33](#33-live-candidates-ambiguous-handoff-records-and-stamp-cost) as owed reviews

---

## 29. Shadow report: landing survival check and rollback detection

> **Spawned-by:** section 26 (review)

> **User impact:** the shadow record infers each landing's outcome from content with its own rules, narrowed in `bb501aed4` without a round reading them; until the bus's survival check replaces them, a landing they misjudge can still pass or block the trial.

Section 26 (Shadow cycle: Git config isolation and rollback reporting) stopped its review chain (the spiral detector) with these findings open. Filed by `scripts/review_spawn.py`; fix them as one change, not case by case. The four stopped-round findings (execute bit, reused pathname, repeated patches, unreadable blob) were answered in `bb501aed4` (tests named on each), but two rounds in a row found the class again in the record's own inference (`_path_state`, `_worker_copies` in `scripts/overnight/integrate.py`), so the fix here replaces that inference rather than adding cases.

- [x] The record judges each observed landing with the bus's own survival check against the pinned fetched tip (section 27's `--main-ref`), replacing `_path_state` and `_worker_copies`
  - One rule for whether a landing stands, shared by `integrate-done` and the record; its undecided outcomes stay per-handoff unresolved rows. The four stopped-round items below are its regressions; the item after this one is a requirement the late plan pass at `1ab7cf451` set for the check itself, with no implementation yet.
  - Done: `integrate._judge` calls `lane_bus._landing_stands` on the snapshot tip; `_path_state`, `_segments`, `_net_change`, `_touched_between`, `_broken_since`, `_worker_copies` and `_tip_entries` are deleted.

- [x] The proposed shared survival check can approve an adapted edit that was later removed
  - P2, plan pass at `1ab7cf451`, `todo/00-infrastructure/TODO-11-lanes-and-integration.md:1022-1023`
  - Moved from section 26's late plan pass: it is a rule for the survival check this section builds.
  - Fixed: an adapted landing stands only while each path holds the entry it had at its landing (`test_an_adapted_landing_stands_only_as_it_was_confirmed`).
- [x] Removing a landed script's execute bit still counts as agreement
  - P2, round pass at `2d61df2ad`, `scripts/overnight/integrate.py:886-891`
  - Recommendation: Evaluate each component the handoff changed, including mode and object type. A surviving content change paired with a reverted mode change must be unresolved. Add a regression that removes only the execute bit after landing.
  - Answered in `bb501aed4`, not yet read by a round (`test_a_dropped_execute_bit_is_not_a_standing_landing`).
  - Fixed by the shared rule: a mode the worker set must survive (`test_a_dropped_execute_bit_is_not_a_standing_landing`).
- [x] Reusing an added pathname can hide a full rollback
  - P2, round pass at `2d61df2ad`, `scripts/overnight/integrate.py:881-884`
  - Recommendation: Require evidence that the addition survives before counting a changed entry at that path. Return unresolved when the available evidence cannot distinguish a continuing edit from a replacement. Cover revert followed by pathname reuse.
  - Answered in `bb501aed4`, not yet read by a round (`test_a_reused_pathname_never_stands_for_a_reverted_addition`).
  - Fixed by the shared rule: a revert of its commit, or a deletion of a created path since the landing, never stands (`test_a_reused_pathname_never_stands_for_a_reverted_addition`, `test_created_files_edited_since_stand_and_a_recreated_one_does_not`).
- [x] Repeated worker patches map to the same landed commit
  - P2, round pass at `2d61df2ad`, `scripts/overnight/integrate.py:831-838`
  - Recommendation: Preserve all matching landing commits and resolve the worker sequence in order, consuming distinct copies. Persist the verified mapping where available. Test a no-picks add, revert and reapply sequence whose three commits were cherry-picked.
  - Answered in `bb501aed4`, not yet read by a round (`test_repeated_worker_patches_use_distinct_copies`).
  - Fixed: no copy mapping is needed; the worker's net change is judged (`test_repeated_worker_patches_use_distinct_copies`).
- [x] An unreadable historical blob still aborts the report
  - P2, round pass at `2d61df2ad`, `scripts/overnight/integrate.py:833-835`
  - Recommendation: Translate patch-ID read failures and timeouts into an unresolved reason for the affected handoff. Test a readable fetched tree with an unavailable historical blob and assert that the JSON report still includes an independent row.
  - Answered in `bb501aed4`, not yet read by a round (`test_an_unreadable_historical_blob_leaves_only_its_landing_undecided`).
  - Fixed: an unreadable tree or blob raises in the bus and is that landing's undecided row (`test_an_unreadable_historical_blob_leaves_only_its_landing_undecided`, `test_a_damaged_tree_on_the_tip_alone_is_never_read_as_a_rollback`).

- [x] An unpublished landing can count as a confirmed rollback
  - P2, plan pass at `3c5133369`, `todo/00-infrastructure/TODO-11-lanes-and-integration.md:1126-1127`
  - Recommendation: Require the recorded main_sha to be readable and an ancestor of the pinned tip before classifying survival or rollback. Keep missing ancestry and read failures undecided. Retain test_an_unreadable_or_unpublished_landing_is_undecided with a complete worker receipt.
  - Fixed: the landing must be on the snapshot tip before anything is judged, and undone needs its change on the recorded landing (`test_an_unreadable_or_unpublished_landing_is_undecided`).
- [x] A fetch during the report invalidates the pinned snapshot
  - P2, plan pass at `3c5133369`, `scripts/lane_bus.py:4027-4032`
  - Recommendation: Separate the terminal command's live-ref guard from the survival check over an immutable SHA. Have the record use the latter and test advancing origin/main after the snapshot.
  - Fixed: `_landing_stands` reads a commit, never a ref; only `integrate-done` keeps the live-ref guard (`test_a_fetch_during_the_report_never_moves_the_snapshot_it_reads`).
- [x] A generated-file refresh can invalidate a standing landing
  - P2, plan pass at `3c5133369`, `scripts/lane_bus.py:4074-4085`
  - Recommendation: Derive the non-generated worker path set once and use it for survival, adapted-entry equality, and rollback. Preserve the generated-refresh regression with populated base_sha and head_sha.
  - Fixed: `_landing_paths` leaves the generated paths out for survival, adaptation and rollback alike (`test_generated_files_folded_into_a_pick_are_not_its_change`).
- [x] An unreadable blob can invalidate independent handoffs
  - P2, plan pass at `3c5133369`, `scripts/lane_bus.py:4045-4051`
  - Recommendation: Restrict historical blob reads to commits relevant to the handoff's paths or landing evidence. Extend the unreadable-blob regression with a good handoff that landed before the damaged commit and assert that it still stands.
  - Fixed: the revert scan reads only commits touching the paths the handoff's commits touched, and hashes a commit only when a later one could revert it (`test_only_commits_touching_the_landing_s_paths_are_read_and_nothing_is_written`).
- [x] The verifier can run past the report's 600-second deadline
  - P2, plan pass at `3c5133369`, `scripts/lane_bus.py:4047-4056`
  - Recommendation: Pass the report deadline through the shared verifier and bound every Git subprocess by the remaining time. Exercise the existing one-deadline regression through the bus Git calls.
  - Fixed: `lane_bus.git_deadline` bounds every bus git call and `integrate.candidate_clock` sets it (`test_the_bus_starts_no_git_after_the_report_s_deadline`, `test_a_slow_bus_read_spends_the_scan_s_time`).

- [x] [plan-delivery, record] Reverting only the hand-resolved file can still count as agreement
  - P2, completion pass at `3034be03a`, `scripts/lane_bus.py:4275-4281`
  - Recommendation: Compare the non-generated paths changed by the handoff's confirmed main-side picks against their landed entries. Run the split-file regression in both restoration orders and assert that either partial restoration leaves the row unresolved.
  - Fixed: an adapted landing also holds every path its own landing commits touched to its confirmed entry (`lane_bus._own_paths`; `test_restoring_only_the_hand_resolved_file_of_an_adapted_landing_does_not_stand`).
- [x] [plan-delivery] An unrelated batch member can prevent recognition of a full rollback
  - P2, completion pass at `3034be03a`, `scripts/overnight/integrate.py:861-872`
  - Recommendation: Derive the adapted handoff's rollback evidence from its recorded landing commits. Cover two handoffs sharing a batch tip, then restore only the adapted handoff and assert that it is undone while the other stands.
  - Fixed: adapted rollback is judged over the handoff's own recorded landing commits, not the whole batch (`test_an_adapted_landing_rolled_back_beside_a_batch_neighbour_is_undone`).
- [x] [plan-delivery, record] A missing landed blob can still produce agreement
  - P2, completion pass at `3034be03a`, `scripts/lane_bus.py:4295-4298`
  - Recommendation: Verify readability of the distinct blobs used as positive landing evidence under the existing deadline. Add a regression with a missing blob still referenced by both trees and an independent readable handoff that continues to stand.
  - Fixed: the tip blobs a landing stands on are checked readable in one `cat-file --batch-check` (`lane_bus._blobs_readable`; `test_a_missing_blob_both_trees_still_name_is_undecided`).

- [x] A missing hand-resolved blob still counts as agreement
  - P2, reconciliation pass at `fbe5ce35d`, `scripts/lane_bus.py:4339-4351`
  - Recommendation: Include the current entries for every non-generated path used as adapted landing evidence in the blob check, including when the fetched tip equals the landing. Test a missing b.c blob at both tips and assert that an independent handoff still stands.
  - Fixed: the adapted landing's extra paths are evidence at every tip, its own landing included (`test_a_missing_hand_resolved_blob_is_undecided_at_the_landing_and_after`).
- [x] The blob check accepts a readable header with a damaged payload
  - P2, reconciliation pass at `fbe5ce35d`, `scripts/lane_bus.py:4150-4155`
  - Recommendation: Consume each distinct evidence blob's payload under the existing deadline and turn a failed or incomplete read into ReadError. Add a regression that preserves the object header, damages the payload, and verifies that only the affected row becomes unresolved.
  - Fixed: `_blobs_readable` reads every evidence blob whole in one `cat-file --batch` (`test_a_blob_with_a_damaged_payload_is_undecided`).
- [x] Same-file batch neighbours still contaminate rollback evidence
  - P2, reconciliation pass at `fbe5ce35d`, `scripts/overnight/integrate.py:863-874`
  - Recommendation: Derive the mode and content changes from A's recorded picks and their parents. Add a same-file regression where A changes mode, B changes bytes, and restoring the mode classifies A as undone while B stands.
  - Fixed: adapted rollback reads each path's change from before the first to after the last of the handoff's own commits touching it (`test_a_same_file_batch_neighbour_does_not_hide_a_mode_rollback`).


> **Test runner:** `python3 -m pytest -q scripts/overnight/tests/test_integrate.py`, with the bus suites `test_lane_bus_integrator.py`, `test_four_lanes.py`, `test_lane_landing_bytes.py` and `test_lane_bus_scoped_receipt.py` beside it in `scripts/overnight/tests/run-all.sh`.
> **Notes:**
> - Shipped: the shadow record judges every observed landing with `lane_bus._landing_stands`, the check `integrate-done` runs, on the snapshot of the fetched main: it stands when the check passes, is undone when every path of its change is back (for an adapted landing, each path its own landing commits touched, read from before the first to after the last of them), and is undecided otherwise with the reason; a failed read (`lane_bus.ReadError`) is never evidence and every evidence blob is read whole; one deadline bounds every bus git call (`lane_bus.git_deadline`); entries are read once per revision and commit path sets once per commit.
> - Downstream: [§31](#31-shadow-report-bounded-line-alignment) holds the line alignment class the spiral detector stopped on (a bounded diff for both callers, replacing the size cap and the trims).
> **Verified:** 2026-12-05 | commit `2e1009c4e` | 17/17 items | `test_integrate.py` 144 passed; `test_lane_bus_integrator.py` and `test_lane_bus_scoped_receipt.py` 62, `test_four_lanes.py` and `test_lane_landing_bytes.py` 87 | ruff clean | every fix mutation-checked red (29 mutations)
> **Quality reviewed:** 2026-12-05 | Codex manifest rows: plan 2, round 6, performance 8, completion 2, reconciliation 2 | the round chain was stopped by the spiral detector after round 3 on the alignment class, filed in [§31](#31-shadow-report-bounded-line-alignment) with the two later performance findings of that class | every other finding fixed with a regression; the completion and reconciliation gaps (all in the adapted-landing evidence class, closed by reading the handoff's own landing commits) were fixed in the same cycle at `fbe5ce35d` and `2e1009c4e` and not re-reviewed, so no pass read `2e1009c4e`
---

## 30. Lane bus: stale calls must not overwrite newer landing receipts

> **Spawned-by:** section 27 (review)

> **User impact:** A stale runner import can still receive the instruction to review on main, and the other findings below, stay in the shipped code until this section lands.

Section 27 (The lane bus serves an integrator checkout) stopped its review chain (the spiral detector) with these findings open. Filed by `scripts/review_spawn.py`; fix them as one change, not case by case.

- [x] A stale runner import can still receive the instruction to review on main
  - P2, round pass at `cf6775dd7`, `scripts/lane_bus.py:3427-3429`
  - Recommendation: Bind the caller to the handoff under the initial lock before classifying review eligibility. Add a no-carry handoff held by the integrator to the runner-import tests and require exit 67.
  - Fixed in 813da7bb6: `_importable` binds the caller before it judges the chain (test: `test_a_stale_runner_import_is_told_it_is_stale_before_the_chain_is_judged`); unreviewed until this section's round.
- [x] An old done call can overwrite a newer attempt’s durable landing receipt
  - P2, round pass at `cf6775dd7`, `scripts/lane_bus.py:4201-4209`
  - Recommendation: Check attempt identity unconditionally at the final lock. When completing an interrupted notification, use the receipt already persisted under that lock. Test a replacement attempt with a distinct main SHA and a crash after its first durable write.
  - Fixed in 813da7bb6: `_same_attempt` on every path, the stored receipt replayed (test: `test_an_old_done_does_not_rewrite_the_next_attempt_s_landing`).
- [x] An archived rollback rejection can rewrite a newer attempt’s fix request
  - P2, round pass at `cf6775dd7`, `scripts/lane_bus.py:4313-4325`
  - Recommendation: Validate the supplied attempt even during interrupted rejection. Replay the persisted rejection payload when finishing notification. Cover a delayed reject(A) after the first durable write of reject(B), asserting exit 67 and preservation of B’s reason.
  - Fixed in 813da7bb6: a named attempt is checked when finishing, the stored rejection replayed (test: `test_an_old_proof_does_not_rewrite_the_next_attempt_s_rejection`).
- [x] A partial record still truncates a fast-forward landing receipt
  - P2, round pass at `cf6775dd7`, `scripts/lane_bus.py:4051-4055`
  - Recommendation: Build the complete receipt on the ancestor path as well. Extend the partial-record regression with a fast-forward and assert that both main-side SHAs are persisted in order.
  - Fixed in 813da7bb6: the ancestor path maps every worker commit (test: `test_a_fast_forward_landing_records_every_worker_commit`).
- [x] A nearby edit can hide a real reapplication of the batch
  - P2, reconciliation pass at `535ae13c0`, `scripts/lane_bus.py:3192-3198`
  - Recommendation: Verify whether the batch’s changed content was restored, preserving unrelated edits. Treat an ambiguous replay as a refusal. Extend the singleton fixture with a nearby stamp-context edit between R and its revert and assert that rejection leaves the claim with main.
  - Fixed: after a proven rollback the batch's picks are judged by content at the tip (`_batch_content_on_tip`: the batch's change re-merged onto each path it changed; ambiguous reads as live), not by patch identities (test: `test_a_batch_brought_back_with_a_nearby_edit_is_live`).
- [x] A delayed runner call can overwrite the integrator’s landing note during recovery
  - P2, reconciliation pass at `535ae13c0`, `scripts/lane_bus.py:182-188`
  - Recommendation: Bind terminal recovery to the stored attempt and checkout whenever the handoff retains an attempt. Build a retried notification entirely from the stored receipt. Test a crash after B’s first landing write followed by delivery of A’s runner command with a distinct note.
  - Fixed: a handoff that keeps an integrator attempt binds every terminal call to it, landed or rejected included, and a finished landing replays its stored note (test: `test_landing_recovery_is_bound_to_the_attempt_that_landed`).
- [x] A stale reject returns exit 2 once its successor has finished
  - P2, reconciliation pass at `535ae13c0`, `scripts/lane_bus.py:4384-4388`
  - Recommendation: Check the named attempt immediately after loading the handoff, before state or claim classification. Extend the delayed-reject test through B’s completed landing and assert exit 67 with no writes.
  - Fixed: reject binds the named attempt right after loading the handoff, before any state check (same test).
- [x] Restoring one complete pick can pass the rollback check
  - P2, reconciliation pass at `18e68730f`, `scripts/lane_bus.py:3160-3163`
  - Recommendation: Require evidence that every recorded change remains absent before releasing the claim. Add a regression with two picks in one file and a mixed commit restoring only the first. Assert that reject refuses and main retains ownership.
  - Fixed: the content re-merge is replaced: after a proven rollback any net change (bytes or mode) to a non-generated batch path between R and the tip reads as live and the claim stays with main (test: `test_any_change_to_a_batch_path_after_the_rollback_keeps_the_claim`).
- [x] A restored executable bit is invisible to the batch check
  - P2, reconciliation pass at `18e68730f`, `scripts/lane_bus.py:3154-3162`
  - Recommendation: Compare Git tree entry modes alongside blob contents, as the rollback proof already does. Cover a 100644-to-100755 pick restored in a mixed commit after R.
  - Fixed: the same path check sees mode changes, since `git diff --name-only` lists them (same test, `mode` case).
- [x] An archived reject still returns retry during requeue recovery
  - P2, reconciliation pass at `18e68730f`, `scripts/lane_bus.py:4408-4409`
  - Recommendation: Check the supplied ID against the archive before classifying a pending requeue. Extend the interrupted-requeue fixture to deliver the old reject before reaping and assert exit 67 with no writes.
  - Fixed: done, reject and rollback-begin check a named attempt against the archive before a pending requeue is classified (test: `test_an_archived_attempt_is_stale_while_its_requeue_is_pending`).
- [x] Reject can release a live pick when a later batch commit canceled its path change
  - P2, reconciliation pass at `76d6c9079`, `scripts/lane_bus.py:3149-3153`
  - Recommendation: Include non-generated paths touched by recorded picks in the set compared against the R-to-tip changes. Add a regression with a canceled path inside the batch and a mixed reapplication after R. Assert that reject refuses and main retains the claim.
  - Fixed: the batch-live path set also holds every path a recorded pick touched (test: `test_a_pick_whose_path_the_batch_changed_back_is_still_judged`).
- [x] An attempt archived during terminal verification still returns retry
  - P2, reconciliation pass at `76d6c9079`, `scripts/lane_bus.py:4510-4515`
  - Recommendation: Compare the attempt snapshot immediately after reloading the handoff at each terminal verb's final lock, before checking pending intent or state. Interrupt requeue between the terminal verb's two locks and assert exit 67 with no terminal writes.
  - Fixed: at the final lock of done, reject and rollback-begin the archive and attempt checks run before a pending requeue is classified (test: `test_an_attempt_archived_between_the_locks_is_stale`).
- [x] Reject reads the two batch path lists twice when main moved past R on unrelated paths
  - P3, performance pass at `76d6c9079`, `scripts/lane_bus.py:4470-4472`
  - Recommendation: Seed `_unreverted_commits_on_tip`'s liveness cache with the early check's false result; assert `_batch_paths_changed_since` runs once in the unrelated-tail test.
  - Fixed: reject passes its early answer to `_unreverted_commits_on_tip` (`batch_live`), so the batch's liveness is read once (`test_an_unrelated_commit_after_the_rollback_needs_no_merge_work`).

- [x] The cached result can describe a different batch from the one proved
  - P2, plan pass at `2f4636260`, `scripts/lane_bus.py:4774-4776`
  - Fixed: `_rollback_proof` returns R, B and T as commit IDs and every later batch comparison uses them (`test_a_batch_ref_that_moves_after_the_proof_does_not_release_the_claim`).

- [x] Main can advance after the final tip check and before the claim moves
  - P2, round at `fb6338ab8`, `scripts/lane_bus.py` integrate-reject
  - Fixed: reject, done and rollback-begin re-read the tip under the lock their write is made in (`test_main_moving_while_reject_waits_for_its_final_lock_keeps_the_claim`, `test_main_moving_while_done_waits_for_its_final_lock_lands_nothing`).
- [x] A verification refusal masks an attempt archived meanwhile
  - P2, round at `fb6338ab8`, `scripts/lane_bus.py` integrate-reject
  - Fixed: reject, done and rollback-begin report a refusal from their git checks as stale first when the attempt ended (`lane_bus._stale_first`; `test_a_live_batch_refusal_for_an_archived_attempt_reads_stale`, `test_a_verification_refusal_for_an_archived_attempt_reads_stale`).
- [x] A retired checkout hides the archived-attempt result
  - P2, round at `fb6338ab8`, `scripts/lane_bus.py` `_terminal_tree`
  - Fixed: a refused `--tree` is checked for a stale attempt first (`test_a_retired_checkout_of_an_archived_attempt_reads_stale`).
- [x] The moving-ref regression accepts any refusal
  - P3, round at `fb6338ab8`; fixed: it asserts the liveness check got the proven B and T and the refusal names the changed batch path.
- [x] A concurrent landing can leave its stored receipt unannounced
  - P2, round 2 at `84b0340df`; fixed: done recognises a landing already on record before it reads the tip, and replays its receipt (`test_a_concurrent_landing_is_announced_even_after_main_moved`).
- [x] A git timeout bypasses the archived-attempt check
  - P2, round 2 at `84b0340df`; fixed: `_stale_first` also checks after a git timeout, and the CLI reports a timeout as exit 2 with a message (`test_a_git_timeout_during_verification_reads_stale_for_an_archived_attempt`).
- [x] A tip change during verification still prevents receipt replay
  - P2, round 3 at `58dec4d2e`, the second time the receipt-replay class reopened; fixed by replacing the mechanism, not the case: done carries any verification failure (refusal or git timeout) to its final lock, which checks the attempt, then announces a landing already on record, and raises the failure only when nothing landed (`test_a_landing_recorded_while_verification_fails_is_still_announced`).
- [x] A git launch failure bypasses receipt recovery
  - P2, round 4 at `beb2fa78d`; fixed: an `OSError` from the verification is carried to the final lock with the rest (`test_a_landing_recorded_while_verification_fails_is_still_announced[launch]`).
- [x] A completed notification makes a concurrent caller report failure
  - P2, round 4 at `beb2fa78d`, and round 5 at `b0139c35c` (a successful verification, and a pending notification finished meanwhile); fixed by deciding done's final lock from the locked record first: a landing of this attempt already announced is returned as it is, a pending one is announced from its receipt, and only with nothing landed does the call's own verification count (`test_a_landing_announced_meanwhile_is_returned_unchanged`, `test_a_pending_notification_finished_meanwhile_is_not_sent_again`).
- [x] A slow tip read under the bus lock can exhaust another lane's lock wait
  - P2, performance at `7d5a36cd9`; fixed: reject, done and rollback-begin read the tip under the lock with one git process inside `LOCKED_TIP_SECS` (2 s), after their cheap checks, and a read past it is a retryable refusal (`lane_bus._tip_under_lock`; `test_the_tip_read_under_the_lock_is_bounded`, `test_a_superseded_reject_reads_no_tip_under_the_lock`).
- [x] A concurrent done prints its receipt while holding the bus lock
  - P2, performance at `7d5a36cd9`; fixed: the announced receipt is printed after the lock is released (`test_a_landing_announced_meanwhile_is_returned_unchanged`).
- [x] The usual rollback rejection repeats settled ancestry checks
  - P3, performance at `7d5a36cd9`; fixed: an attempt that began at the batch's B or T asks nothing further, and the proof checks its picks with one strict merge-base each (`test_an_unrelated_commit_after_the_rollback_needs_no_merge_work`).
- [x] A concurrent done still encodes its receipt under the bus lock
  - P3, performance 2 at `3c40acd50`; fixed: the handoff is carried out of the lock and encoded there (`test_a_landing_announced_meanwhile_is_returned_unchanged`).

- [x] [plan-delivery] A fetch can still move main between verification and claim transfer
  - P2, completion pass at `2ceef61c5`, `scripts/lane_bus.py:4916-4922`
  - Recommendation: Hold a Git ref transaction that verifies the expected tip through the durable decision, or otherwise serialize ref updates with that decision. Exercise an independent ref update after the final read and before the first handoff write. Apply the same protection to done and rollback-begin.
  - Fixed: reject, done and rollback-begin hold git's lock on the ref they decided on (a verified, prepared `update-ref --stdin` transaction, never committed) until their records are written (`_hold_tip`; `test_main_cannot_move_while_a_terminal_verb_writes_its_records`, `test_a_held_tip_cannot_move_until_it_is_released`).
- [x] [plan-delivery] Rejection recovery can replace an empty stored artifact
  - P2, completion pass at `2ceef61c5`, `scripts/lane_bus.py:4958-4959`
  - Recommendation: During interrupted rejection, take the artifact exclusively from the stored handoff. Extend the crash-recovery test to assert that both the final handoff and the worker message preserve an empty artifact.
  - Fixed: an interrupted rejection takes its artifact from its record only (`test_an_interrupted_rejection_keeps_its_own_empty_artifact`).
- [x] [plan-delivery] A Git launch failure masks an archived attempt
  - P2, completion pass at `2ceef61c5`, `scripts/lane_bus.py:220-224`
  - Recommendation: Include `OSError` in `_stale_first`'s reclassification path. Exercise a launch failure after archiving for reject and rollback-begin, and preserve the original error for a current attempt.
  - Fixed: `_stale_first` reclassifies an `OSError` too (`test_a_verification_refusal_for_an_archived_attempt_reads_stale[launch-*]`).
- [x] [plan-delivery] Import checks requeue and state before caller identity
  - P2, completion pass at `2ceef61c5`, `scripts/lane_bus.py:3704-3708`
  - Recommendation: Check archive membership and caller identity before pending intent or state at both import reads. Extend the interrupted-requeue fixture to import and cover the delayed runner call during rollback.
  - Fixed: `_importable`, which both import reads use, checks the archive and the caller's attempt before the pending requeue and the state (`test_an_import_from_an_ended_attempt_reads_stale_before_the_pending_requeue`, `test_a_runner_import_during_the_integrator_s_rollback_reads_stale`).
- [x] [record] Section 27 still points readers to an open performance item that section 30 closed
  - P3, completion pass at `2ceef61c5`, `todo/00-infrastructure/TODO-11-lanes-and-integration.md:1078-1081`
  - Recommendation: Keep the historical review outcome dated and update the downstream reference to identify where section 30 closed the duplicate scan.
  - Fixed: section 27's downstream and quality notes say where section 30 closed it.
- [x] [record] The terminal-verb guide promises one receipt entry per worker commit for adapted landings
  - P3, completion pass at `2ceef61c5`, `docs/infrastructure/parallel-lanes.md:40`
  - Recommendation: Limit the one-to-one description to ancestor and cherry-pick mappings. Describe the recorded picks or resolution commits used for an adapted landing.
  - Fixed: the guide limits one-to-one to ancestor and cherry-pick landings, describes the adapted case, and names the tip hold.

- [x] Rejection recovery can transfer the claim after the batch becomes live again
  - P2, reconciliation pass at `2448bc1f0`, `scripts/lane_bus.py:4962-4969`
  - Recommendation: Distinguish an outstanding claim transfer from an outstanding notification. Persist enough rollback evidence to revalidate and hold the ref before completing an outstanding transfer. Extend the existing crash test to restore a batch path before retry and assert main retains the claim and no fix request is sent.
  - Rejected (2026-12-05, verified at `scripts/lane_bus.py` reject and the reaper's `interrupted-integrate-reject`): the rejection's decision point is the handoff write, made while the decided tip is held, so finishing an interrupted transfer completes a decision that was valid when written; a fetch that restores a batch path after that write is the same state as a fetch after a completed rejection, which no verb can prevent and the next integration attempt meets on main.
- [x] A rejection straight from ready records an unprotected main tip
  - P2, reconciliation pass at `2448bc1f0`, `scripts/lane_bus.py:4937-4942`
  - Recommendation: Include `decision_tip` in the final ref verification and hold. Add a `ready` case to the terminal-write regression that attempts to advance the ref before the handoff write.
  - Fixed: the tip a ready rejection reads is re-read and held under the final lock like a batch verdict's (`test_main_cannot_move_while_a_terminal_verb_writes_its_records[integrate-reject-ready]`).
- [x] Short published ref names pass verification but fail the new lock step
  - P2, reconciliation pass at `2448bc1f0`, `scripts/lane_bus.py:2743-2745`
  - Recommendation: Resolve the supplied name to its unambiguous full ref and use that same ref for verification and locking. Cover `--main-ref origin/main` with a competing update to `refs/remotes/origin/main`.
  - Fixed: `_tip_under_lock` returns the full ref git resolved for a short name, and that ref is held (`test_main_cannot_move_while_a_terminal_verb_writes_its_records[integrate-reject-short]`).
- [x] The launch-error regression omits reject and the current-attempt case
  - P3, reconciliation pass at `2448bc1f0`, `scripts/overnight/tests/test_lane_bus_integrator.py:1056-1076`
  - Recommendation: Inject a launch failure in reject's Git scan for both an archived and a current attempt. Assert exit 67 for the archived call, the original launch-error classification for the current call, and no rejection or claim writes in either case.
  - Fixed: `test_a_git_launch_failure_in_reject_s_scan_reads_stale_only_for_an_ended_attempt` covers reject, archived (67) and current (2, `BlockingIOError`), with no rejection or claim write.

- [x] A short symbolic ref can move while its target is locked
  - P2, reconciliation pass at `02300f718`, `scripts/lane_bus.py:2725-2730`
  - Recommendation: Preserve the named ref when resolving shorthand and protect its symbolic binding as well as the target, or refuse symbolic aliases before recording a decision. Cover `origin/HEAD` being retargeted during the terminal write.
  - Fixed: a symbolic name (`origin/HEAD`, `refs/remotes/origin/HEAD`) is refused before any decision; only a name git reads as itself is held (`test_a_symbolic_main_ref_is_refused_rather_than_held_by_its_target`).
- [x] Losing Git metadata after the decision read disables verification
  - P2, reconciliation pass at `02300f718`, `scripts/lane_bus.py:4969-4976`
  - Recommendation: Use `if decided:` for the final verification. Once a Git read supplied the decision, let an unavailable repository fail that verification before either record is written. Add a ready-rejection regression that makes `.git` unavailable between reads and checks that the claim and handoff stay intact.
  - Fixed: reject checks again whenever a git read decided it, and done whenever its verification read git, so an unreadable checkout refuses with nothing written (`test_a_ready_rejection_whose_checkout_vanishes_writes_nothing`, `test_a_landing_whose_checkout_vanishes_after_verification_writes_nothing`).

> **Test runner:** `python3 -m pytest -q scripts/overnight/tests/test_lane_bus_integrator.py scripts/overnight/tests/test_lane_bus_scoped_receipt.py`, with `test_four_lanes.py`, `test_lane_landing_bytes.py` and `test_integrate.py` beside them in `scripts/overnight/tests/run-all.sh`.

> **Notes:**
> - Shipped: every attempt-taking terminal verb reads stale (67) when its attempt ended, whatever else failed for it (a refusal, a git timeout, a git launch failure); done decides its final lock from the locked record first, so a landing another caller of the same attempt recorded is announced from its receipt or returned unchanged; reject proves a rolled-back batch once with pinned commit IDs; reject, done and rollback-begin read main's tip again under their final lock within 2 s and hold git's lock on that ref until their records are written; an interrupted rejection keeps its own stage, reason and artifact; import checks the caller's attempt before the pending requeue and the state.
> - Rejected: finishing an interrupted claim transfer does not re-check main, because the rejection's decision point is its handoff write, made under the held tip (the reason is on the item).
> - Downstream: [§32](#32-integrator-checkout-symbolic-targets-and-git-metadata-trust) holds the tip-hold class the reconciliation chain kept reopening (a symbolic target that passes the suffix check, a checkout that returns between reads, an enclosing checkout).

> **Verified:** 2026-12-05 | commit `3ece4ea5b` | 39/39 items here, 3 moved to §32 | `test_lane_bus_integrator.py` and `test_lane_bus_scoped_receipt.py` 97 passed, `test_four_lanes.py` and `test_lane_landing_bytes.py` 87, `test_integrate.py` 144 | ruff clean | every fix mutation-checked red
> **Quality reviewed:** 2026-12-05 | Codex manifest rows: plan 2, round 12, performance 4, completion 2, reconciliation 6 | the round chain was stopped by the spiral detector after round 5 on the same-attempt done class, which was then redesigned once (done decides its final lock from the record); performance pass 2 approved `3c40acd50` with one P3, fixed; the completion pass and two reconciliation passes were fixed in the same cycle; the third reconciliation pass, at `3ece4ea5b`, reopened the tip-hold class a third time, so its three P2s are filed in [§32](#32-integrator-checkout-symbolic-targets-and-git-metadata-trust) under the watcher's steer and not fixed here

---

## 31. Shadow report: bounded line alignment

> **Spawned-by:** section 29 (review)

> **User impact:** The report's alignment cap blocks rollback recovery, and the other findings below, stay in the shipped code until this section lands.

Section 29 (Shadow report: landing survival check and rollback detection) stopped its review chain (the spiral detector) with these findings open. Filed by `scripts/review_spawn.py`; fix them as one change, not case by case.

- [x] The report's alignment cap blocks rollback recovery
  - P2, round pass at `0ee375d70`, `scripts/lane_bus.py:2798-2802`
  - Recommendation: Scope the report budget to deadline-bound calls or align sparse changes with a bounded algorithm that recovery can also use. Exercise integrate-rollback-begin with a hand-resolved pick and two widely separated edits.
  - Fixed in 665f0595e: the cap and the start check bind only under `lane_bus.git_deadline`, which only `integrate.candidate_clock` sets, and no bus call runs under it outside the report's landing scan; `integrate-rollback-begin` and `integrate-done` align without a cap (`test_alignment_is_bounded_in_size_and_by_the_deadline`, two edits 2,998 lines apart).

- [x] Line alignment uses a bounded diff for both callers, not a size cap
  - P2, performance pass at `4fa085de5`, `scripts/lane_bus.py:2797-2811`: `integrate-done` aligns with no cap, so a repetitive file with edits near both ends costs quadratic time (3,000 repeated lines took 0.77 s); the report's cap refuses two small edits far apart.
  - Done when: `_line_opcodes` is replaced by a bounded diff (git's own diff under the deadline, or a linear-space Myers diff with a work limit) that both callers use; the exact-object shortcut stays; a test covers two edits 20,000 lines apart and a repetitive middle.
  - P2, performance pass at `4cfb98494`, `scripts/lane_bus.py:2797-2804`: the shared head and tail trims run to the end with time left at entry (1.5 million equal lines took 68.5 ms past a 1 ms deadline); the replacement checks the deadline as it scans.
  - Fixed in `02db237df`..`83ba2d62f`: linear-space Myers diff with integer line interning, streaming Git diff fallback, cached Git worker profiles, and deadline polling across both callers (`scripts/overnight/tests/test_section31_bounded_alignment.py`, 33 tests; `test_integrate.py` + `test_lane_bus_integrator.py`, 309 passed).
- [x] [plan-delivery] Line preparation overruns the report deadline
  - P2, completion pass at `a836bfdbb`, `scripts/lane_bus.py:7010-7017`
  - Fixed in `83ba2d62f`: byte-sensitive deadline polling in line preparation and prefix-map construction with 3,500 x 32 KiB whitespace regression.
- [x] [plan-delivery] Git fallback reintroduces the exhausted Myers edit limit
  - P2, completion pass at `a836bfdbb`, `scripts/lane_bus.py:7329-7333`
  - Fixed in `83ba2d62f`: shared-line check before re-diffing coalesced replace spans preserves disjoint replacements across unchanged blank lines.
- [x] [plan-delivery] Carry accounting still rejects valid records at CR chunk boundaries
  - P2, completion pass at `a836bfdbb`, `scripts/lane_bus.py:6418-6447`
  - Fixed in `83ba2d62f`: resolves carried trailing CR against the next chunk's first character before charging subsequent records, with offset-sensitive CR and CRLF regressions.
- [x] [record] The follow-up lists already implemented findings as open
  - P3, completion pass at `a836bfdbb`, `todo/00-infrastructure/TODO-11-lanes-and-integration.md:3192-3208`
  - Fixed in this stamp commit: reconciled section 60 notes against `db6905ebf`, `a836bfdbb`, and `83ba2d62f` and regenerated plan counts.

---

> **Deferred:** Removed by the three-lane system (operator 2026-12-14, Q153): the scripted integrator is gone and main lands every handoff by hand; revivable from git history -> XREF: 00-infrastructure/TODO-11-lanes-and-integration.md §61 (item: "The lane code goes: `lanes.py`, `lane_bus.py`, `lane.sh`, `lane-desktop.sh`, `lane_registry.py`, `lane5/`, `mechanics/`, the lane map and registry, their hooks, tests, prompts and docs")

## 32. Integrator checkout: symbolic targets and Git metadata trust

> **Spawned-by:** section 30 (review)

> **User impact:** A symbolic main ref can still be retargeted while a terminal verb writes its decision, and the other findings below, stay in the shipped code until this section lands.

Section 30 (Lane bus: stale calls must not overwrite newer landing receipts) reopened its tip-hold class a third time in its last reconciliation pass at `3ece4ea5b`; under the watcher's steer the findings are filed here rather than given another redesign pass. Fix them as one change: bind every final tip read and hold to the checkout's own git directory and to the exact ref the caller named, not case by case.

- [/] A symbolic target can pass the suffix check
  - P2, reconciliation pass at `3ece4ea5b`, `scripts/lane_bus.py:2727-2732`
  - Recommendation: Resolve the exact named ref and check its symbolic binding directly. Add a regression with a target ending in the supplied shorthand and assert refusal before either record changes.
- [/] Restoring Git metadata can now publish an unverified landing
  - P2, reconciliation pass at `3ece4ea5b`, `scripts/lane_bus.py:4755-4759`
  - Recommendation: When initial verification was skipped and the checkout is present at the final lock, refuse and retry full verification. Cover restoration with a non-tip SHA and assert that the handoff and claim remain intact.
- [/] The final Git read can silently switch to an enclosing checkout
  - P2, reconciliation pass at `3ece4ea5b`, `scripts/lane_bus.py:2720-2724`
  - Recommendation: Bind the final tip read and hold to the intended checkout's Git directory so missing metadata fails closed. Add a nested-clone regression with equal main tips and verify that disappearance leaves both records intact.
- [/] `integrate-done --adapted` accepts a landing whose earlier worker commits already landed before `pre_integration_main_sha` under a prior or superseding handoff
  - Watcher finding 2026-12-14 (lane-14 handoff `e545a571f3`, changes `ddbdfb5ad` and `c55587199`): verify post-`pre_integration_main_sha` coverage and check remaining paths in `merge-base(worker_base, main_sha)..pre_integration_main_sha` while keeping `_landing_stands` enforcement.
- [/] `lane_bus.py` accepts `message`, `poll`, `ack`, and `hook-inbox` for the registered mechanics session (`lane-10` / `mechanics`)
  - Watcher finding 2026-12-14: main's bus messages to `lane-10` failed with `unknown lane 'lane-10'`; canonicalize `lane-10` and `mechanics` from `.conclave/registry.toml` so main and the mechanics session can exchange bus messages.

- [/] Missing metadata still permits an unverified landing
  - P2, plan pass at `2ea276be5`, `scripts/lane_bus.py:9929-9999`
  - Recommendation: Require successful Git verification for every fresh terminal decision. Treat missing metadata after caller admission as a retryable failure even when it remains absent. Test persistent disappearance across all three verbs.
- [/] The restoration guard conflates recovery with skipped verification
  - P2, plan pass at `2ea276be5`, `scripts/lane_bus.py:10575-10582`
  - Recommendation: Distinguish an existing receipt awaiting notification from a fresh decision requiring Git evidence. Exclude retry_notify_now and interrupted_reject from fresh-decision guards and retain the existing recovery tests.
- [/] Resolving the Git directory independently does not preserve checkout identity
  - P2, plan pass at `2ea276be5`, `scripts/lane_bus.py:5451-5487`
  - Recommendation: Capture the checkout Git directory and common-directory identity at admission, use that binding throughout verification and holding, and revalidate the checkout binding after preparation before publishing. Add an equal-tip gitfile replacement regression.
- [/] Rollback can discard its scan after the hold succeeds
  - P2, plan pass at `2ea276be5`, `scripts/lane_bus.py:9230-9247`
  - Recommendation: Remove the conditional that silently drops scan results. Require the bound checkout to remain valid, complete protected-commit checks against it, and refuse publication on failure. Test disappearance immediately after transaction preparation.
- [/] Sibling receipt writers still publish without holding the verified tip
  - P2, plan pass at `2ea276be5`, `scripts/lane_bus.py:8455-8482`
  - Recommendation: Apply the shared bound tip verification and hold through both receipt writes, using the candidate checkout's detached HEAD for integrate-record --tree. Cover enclosing-repository fallback and movement between verification and publication.
- [/] Shorthand resolution does not specify ambiguity refusal
  - P2, plan pass at `2ea276be5`, `scripts/lane_bus.py:5463-5470`
  - Recommendation: Require exactly one matching full ref for shorthand, reject ambiguity even for equal object IDs, and carry the same canonical ref through the initial scan and final hold. Test colliding local, remote and tag names.

> **Deferred:** Removed by the three-lane system (operator 2026-12-14, Q153): the scripted integrator is gone and main lands every handoff by hand; revivable from git history -> XREF: 00-infrastructure/TODO-11-lanes-and-integration.md §61 (item: "The lane code goes: `lanes.py`, `lane_bus.py`, `lane.sh`, `lane-desktop.sh`, `lane_registry.py`, `lane5/`, `mechanics/`, the lane map and registry, their hooks, tests, prompts and docs")

## 33. Live candidates: ambiguous handoff records and stamp cost

> **Spawned-by:** section 28 (review)

> **User impact:** A pending rejection whose record lost its attempt id, a takeover recorded before the attempt-id contract, or a delivery marker that overflows can still read as settled and let a restart delete the batch journal while a worker waits for its fix request.

Section 28 (The integrator builds stamped live candidates) stopped its review chain (the spiral detector) on the class "an ambiguous handoff record read as settled"; its redesign (`journal_step`, one rule for recovery and a failed begin) went through three plan passes, and the third, at `5ae9631ad`, returned these three in the same class. Under the watcher's steer they are filed here instead of a fourth pass. Fix them as one change in `journal_step`: a record is settled only on a complete, well-formed disposition, never on a state alone.

- [x] A missing attempt ID settles an unfinished rejection
  - P2, plan pass at `5ae9631ad`, `scripts/overnight/integrate.py:1179-1190`
  - Recommendation: For a pending rejection with ambiguous ownership, retain the journal unless the record positively identifies a different owner or a completed disposition. Cover a restart after the first rejection write with the attempt field removed and with it set to an empty string.
  - Implemented in `journal_step`: a `rejected` record with missing/empty `attempt` and no valid archive entry settles only when `_delivered(notified_at)` is `True`; covered by `test_missing_or_empty_attempt_on_pending_rejection_retains_journal_on_restart`.
- [x] A legal pre-upgrade takeover can block every build
  - P2, plan pass at `5ae9631ad`, `scripts/overnight/integrate.py:1179-1182`
  - Recommendation: After checking for a pending intent, recognize a valid archive entry proving that the journaled attempt was superseded. Add a restart fixture containing the record the previous bus wrote for such a takeover.
  - Implemented in `journal_step` via `_archived_attempt(h, attempt)` after `requeue_intent` and damaged-attempt validation; covered by `test_pre_upgrade_takeover_in_archive_settles_journal_and_unblocks_build`.
- [x] Numeric overflow counts as proof that a fix request was delivered
  - P2, plan pass at `5ae9631ad`, `scripts/overnight/integrate.py:1157-1161`
  - Recommendation: Require a finite positive bus timestamp. Exercise an overflowing numeric literal through JSON decoding and restart, and assert that the journal survives.
  - Implemented in `_finite_pos` / `_delivered` (`math.isfinite` + `OverflowError` guard); covered by `test_overflowing_notified_at_json_literal_retains_journal_on_restart`.
- [x] Each stamp reparses main's whole receipt manifest to find rows the importer just published
  - P3, performance pass at `30a39e4e2`, `scripts/overnight/integrate.py` `_imported_rows`
  - Fix: `lane_bus.py integrate-import` returns the rows it published (and the placed rows on its unchanged path); the stamp builds the review copy from that result, keeping the order and completeness checks.
  - Consumer side implemented in `Live.member` / `_imported_rows` (consumes `imp["rows"]` directly when supplied, and avoids full-manifest reparse via pre-import offset tail read on `imported` and bounded reverse-chunk scan on `unchanged`, covered by `test_imported_rows_avoids_full_manifest_reparse_and_tracks_newest_publication`); producer side in `scripts/lane_bus.py` is `[routing] claude` and parked for `main` (message `00b6b1570561`).
- [x] A stamp scans the TODO three times to find one checkbox
  - P3, performance pass at `30a39e4e2`, `section_bounds`, `extract_implementation_order`, `_order_row_line`
  - Fix: the structural reader (`scripts/todo-graph/build.py`) returns the chosen row's source line and status column from its one scan, and the stamp reuses it.
  - Implemented via `include_source=True` in `scripts/todo-graph/build.py` (`_walk_implementation_order` / `extract_implementation_order`) and single-scan, single-split reuse in `_stamp_text` / `_order_row_line`; covered by `test_stamp_text_scans_todo_once`.

- [x] [adversarial] The host appends receipts through a candidate-controlled path
  - P1, round pass at `5b717a175`, `scripts/overnight/integrate.py:1344-1347`
  - Recommendation: Build the disposable receipt manifest in host-owned state and expose it read-only at the candidate hook’s expected path. Add a two-member regression that verifies candidate-side changes between stamps cannot redirect the second receipt copy.
  - Fixed in `d9616a136` and hardened in `Live._stamp` / `_judge_receipts` (host-owned snapshot mounted read-only plus isolated host-side affirmative judgment).
- [x] [source-defect] Restart drops the journal on the same ambiguous evidence that stopped begin
  - P2, round pass at `5b717a175`, `scripts/overnight/integrate.py:1280-1287`
  - Recommendation: Apply the positive-evidence rule in reconcile as well. Retain the journal when the record establishes neither a recoverable action nor a known disposition. Extend the failed-begin regression through a restart with the same incomplete record.
  - Fixed in `d9616a136` and hardened in `Live._settle` (reconcile settles only on positive evidence and preserves pending dispositions while ambiguous).
- [x] The stamp and refresh trust a HEAD that candidate tools can move
  - P2, reconciliation pass at `ce33007ed`, `scripts/overnight/integrate.py:1737-1760`
  - Recommendation: Pin the picked commit before running stamp tools and the stamp commit before running the refresh. Verify HEAD against each pinned ID after the respective tools finish, and verify the final commit's parent and tree against those expectations.
  - Fixed in `3127225b6` (picked and stamp commits pinned); reviewed in section 33.
- [x] The count amend can commit a staged review receipt
  - P2, reconciliation pass at `ce33007ed`, `scripts/overnight/integrate.py:1760-1769`
  - Recommendation: Construct the amend from the pinned stamp tree and only the generated entries. Verify its complete tree diff with rename detection disabled. Cover a staged receipt alongside a legitimate count update.
  - Fixed in `3127225b6` (the host builds the amend from the stamp tree); reviewed in section 33.
- [x] The real count hook reports generation failures with exit zero
  - P2, reconciliation pass at `ce33007ed`, `scripts/overnight/integrate.py:1755-1761`
  - Recommendation: Give the integrator a strict refresh mode that reports generation and publication failures for either output, including an unavailable hook. Test a README-render failure through the real hook and verify that the member is not reported built.
  - Fixed in `3127225b6` and hardened in `.githooks/post-commit` / `Live._count_refresh` (single-pass awk badge probe, badge sed failure exit 3, `COUNT_STRICT=1` overrides `SKIP_COUNT=1`, and unavailable hook refused for either `COUNT.md` or `README.md`).
- [x] A clean CRLF checkout can reject the host's own stamp
  - P2, reconciliation pass at `ce33007ed`, `scripts/overnight/integrate.py:1742-1746`
  - Recommendation: Capture the expected canonical Git entry for the host-written TODO before running candidate tools, using the same conversion rules as staging. Compare its mode and object ID after the gates, and cover a CRLF checkout.
  - Fixed in `3127225b6` (the host stages its stamp and compares the index entry); reviewed in section 33.

- [x] Candidate tools can change the receipts consumed by the stamp gate
  - P1, plan pass at `7ce304048`, `scripts/overnight/integrate.py:1766-1772`
  - Recommendation: Create the receipt snapshot in host-owned state and bind it read-only at the hook’s expected path for every sandboxed stamp tool. Add a real-sandbox regression proving that the gate sees the original bytes after plan sync attempts to change them.
  - Implemented in `Live._stamp` / `_sandboxed` / `_commit_hooks` / `_judge_receipts`: receipt snapshot created in `self.state`, mounted `--ro-bind` at `.claude/overnight/reviews/manifest.jsonl`, and affirmatively judged in an isolated host interpreter (`-I`) in its own PID namespace; covered by `test_sandboxed_stamp_binds_receipts_read_only_against_plan_sync_tampering` and `test_host_receipt_judgment_survives_ancestor_rename_and_skipped_gate`.
- [x] An ambiguous record erases the pending rejection before recovery refuses
  - P2, plan pass at `7ce304048`, `scripts/overnight/integrate.py:1636-1641`
  - Recommendation: Preserve the recorded disposition while the handoff is ambiguous. Extend the restart test through repair of the attempt ID and a second restart. Assert that the original rejection is delivered exactly once.
  - Implemented in `Live._settle`: clears `_pend(mid, None)` only when `journal_step(h, attempt) != "unknown"` and re-reads on `BUS_STALE`; covered by `test_ambiguous_record_preserves_pending_rejection_until_repaired` and `test_stale_reply_from_damaged_attempt_tree_preserves_pending_rejection`.
- [x] The proposed receipt cache can return a superseded publication
  - P2, plan pass at `7ce304048`, `scripts/lane_bus.py:3969-3976`
  - Recommendation: Use the backward scan on `unchanged` when the importer omits rows, or bind the cache to a verified manifest generation. Test two publications with identical handoff, tip and job IDs but different transcript paths.
  - Implemented without an unvalidated cache: `unchanged` uses bounded backward chunk scanning from EOF with per-chunk clock checks so the newest publication always wins; covered by `test_imported_rows_avoids_full_manifest_reparse_and_tracks_newest_publication` and `test_imported_rows_respects_candidate_clock_between_chunks`.
- [x] Strict count refresh can publish a stale README badge after a render failure
  - P2, plan pass at `7ce304048`, `.githooks/post-commit:699-705`
  - Recommendation: Propagate badge-generation failure through the strict-mode exit path. Exercise a failure in the badge rewrite after the README renderer succeeds and assert that the member is refused.
  - Implemented in `.githooks/post-commit`: single-pass awk badge probe and `sed -i` failure remove and clear `README_TARGET`, causing `COUNT_STRICT=1` to exit 3; covered by `test_strict_count_hook_refuses_badge_rewrite_failure` and `test_strict_count_hook_refuses_badge_probe_error`.

- [x] · plan-delivery · A fatal ancestry read still sends a worker fix request
  - P2, completion pass at `688ca05b2`, `scripts/overnight/integrate.py:2057-2063`
  - Recommendation: Classify ancestry results at the Git operation boundary. Exit 0 establishes ancestry, exit 1 disproves it, and other exits require a retry. Extend the existing exit-code regression with 128 and assert a ready handoff with zero fix requests.
  - Fixed in `_judge_receipts` (`_tracked_proc_run` treats any exit code other than 0/1 from `git merge-base --is-ancestor` as indeterminate -> requeue); covered by `test_host_receipt_judge_git_launch_failure_requeues_but_rc1_rejects[128-ready]`.
- [x] · record · The normal stamp leaves all 15 section items open
  - P2, completion pass at `688ca05b2`, `todo/00-infrastructure/TODO-11-lanes-and-integration.md:1630-1691`
  - Recommendation: Check each verified body item in the worker record. Keep the unfinished importer obligation reachable under its main owner, then repeat the in-memory stamp and confirm the orphan checker reports zero section 33 items.
  - Fixed: verified section 33 body items marked `[x]`, main-owned `scripts/lane_bus.py` importer items parked as `[/]` naming `main` / `[routing] claude`, and in-memory `stamp_text` + `todo-orphan-check.py` verified clean (0 section 33 orphans).
- [x] · plan-delivery · Neither importer success path returns the promised rows
  - P3, completion pass at `688ca05b2`, `scripts/lane_bus.py:3969-3974`
  - Recommendation: Have the main-owned importer return the actual placed rows on both success paths. Verify through the bus command that the stamp receives the newest transcript paths in manifest order without reopening the manifest.
  - Main side done at integration: `integrate-import` prints `rows` on both success paths (`imported` the rows it appended, `unchanged` the rows already in place); covered by `test_both_import_success_paths_return_the_rows_main_holds`.

> **Test runner:** `python3 -m pytest scripts/overnight/tests/test_integrate_live.py scripts/overnight/tests/test_lane_bus_integrator.py` (226 passed at integration)

> **Notes:**
> - Built on lane-6 (handoff `5f6e2c34a9`, head `e8b91da4c`) and integrated on main as 11 picks ending `295ec1837`; the two importer items parked for main were finished in `bd4d40ced`.
> - Downstream: [§36](#36-live-candidates-git-read-failures-and-deadline-misclassification) holds the two findings left when the chain stopped.

> **Verified:** 2026-12-09 | commits `295ec1837` (lane-6 picks) and `bd4d40ced` (importer rows) | 18/18 items | `test_integrate_live.py` + `test_lane_bus_integrator.py` 226 passed; the importer-rows regression red on the previous `lane_bus.py` | ruff clean
> **Quality reviewed:** 2026-12-09 | Codex manifest rows imported from lane-6: plan (P1, fixed in the build), performance P3, completion P2 (both findings fixed in `e8b91da4c`), reconciliation P3 | stopped chain: the remaining two findings are §36

## 34. Scripted integrator: interrupted returns, rollback classing and push target

> **Spawned-by:** section 24 (review)

> **User impact:** A worker's change that main already undid, or a batch that stopped while it was being returned, can still be held for a person, rejected on a tip that moved, or left half returned, so a lane waits on a decision the integrator could have made.

Section 24 (The scripted integrator lands live batches) ran its second round pass at `79f7ae9b4` over the fixes for the first round's 19 findings. That pass reopened the landing-classification and return classes, so under the watcher's steer (a reopened class is filed, never re-reviewed) its open P2 and P3 findings are filed here. The P1 and the cheap P2s of that pass were fixed in section 24 itself.

- [/] A return that stopped between two bus writes is retired as finished
  - P2, round pass at `79f7ae9b4`, `scripts/overnight/integrate.py` `_gate_refused`, `_rebuild`, `_return`
  - Fix: judge each member with `journal_step` (archived intent, pending announcement, finished disposition) and retire the journal only once every bus write and notification is done.
- [/] A whole-member inverse beside an unrelated edit in the same file classes as mixed
  - P2, round pass at `79f7ae9b4`, `scripts/overnight/integrate.py` `_member_undone`
  - Fix: apply the composed member change in reverse to the tip in a private index and compare, as the bus rollback proof does; test A to B to C back to A with a runner edit elsewhere in the file.
- [/] A green member reverted by one combined commit is refused by the bus
  - P2, round pass at `79f7ae9b4`, `scripts/overnight/integrate.py` `_reject_reverted`, `lane_bus.py` `integrate-reject`
  - Fix: the bus verifies the composed member inverse and the missing stamp for a reverted rejection; test one combined revert with a second member waiting to complete.
- [/] A reverted or post-rollback rejection is not bound to the tip it was classed on
  - P2, round pass at `79f7ae9b4`, `_reject_reverted`, `_owed`
  - Fix: pass `--expect-tip` on both rejection paths, verify it under the bus ref hold, and class again when main moved; test a stamp-only revival between classing and rejecting.
- [/] A resumed land restores the candidate in the default worktree, not the attempt's
  - P2, round pass at `79f7ae9b4`, `scripts/overnight/integrate.py` `push`, `Lander.__init__`
  - Fix: record the attempt's worktree in the journal and use it for the reset, the gates and the terminal bus calls; test a build with `--worktree A` then a plain `land`.
- [/] An accepted re-run whose attempt cannot be read is requested again
  - P2, round pass at `e97d5ec89`, `scripts/overnight/integrate.py` `_rerun`, `_send_reruns`
  - Fix: keep an ambiguous request pending until the run ID, its attempt and a completed cancellation agree; test an accepted request, a stale listing and an unreadable attempt: one send, no hold.
- [/] Retargeting origin between the fetch and the push publishes a judged candidate elsewhere
  - P1, round pass at `7c182325f`, `scripts/overnight/integrate.py` `push`, `rollback`, `_push`
  - Fix: resolve origin's effective URL once per transaction under the push lock and fetch and push that exact destination; test retargeting origin to a second mirror between the two.
- [/] No end-to-end test interrupts a post-rollback requeue and resumes it
  - P3, round pass at `79f7ae9b4`, `scripts/overnight/tests/test_integrate_land.py`
  - Fix: stop the real requeue after its intent and claim writes, resume with unchanged, revived-pick and revived-stamp tips, and assert the handoff, claim, lease and held record.

> **Deferred:** Removed by the three-lane system (operator 2026-12-14, Q153): the scripted integrator is gone and main lands every handoff by hand; revivable from git history -> XREF: 00-infrastructure/TODO-11-lanes-and-integration.md §61 (item: "The lane code goes: `lanes.py`, `lane_bus.py`, `lane.sh`, `lane-desktop.sh`, `lane_registry.py`, `lane5/`, `mechanics/`, the lane map and registry, their hooks, tests, prompts and docs")

## 35. Scripted integrator: rollback and polling performance

> **Spawned-by:** section 24 (review)

> **User impact:** Each landing cycle does more git and bus work than its decision needs, so a large batch, a held member or a transport retry delays every other lane's landing and holds main's push lock longer.

Section 24 (The scripted integrator lands live batches) ran its performance pass at `79b68b26c` after its review cap was spent. Its P1 (a gate that never settles crash-replayed every cycle) and its three P3s were fixed in section 24; the P2s are filed here, one item each.

- [/] A green edit spends seven git processes per path to prove what the object IDs already show
  - `scripts/overnight/integrate.py` `_path_undone`, `class_picks`, `_member_undone`
  - Fix: classify an exact after-entry match directly; build each pick's parent and path map once for both classification passes; merge blobs only for divergent entries.
- [/] An idle cycle runs the full shadow comparison before finding no ready work
  - `scripts/overnight/integrate.py` `ready`, `_compare`
  - Fix: select eligible handoffs from the snapshot first and return the empty result before the scan.
- [/] An unchanged held member is classed again on every poll
  - `scripts/overnight/integrate.py` `land`, `_recheck_held`
  - Fix: track rollback intents directly, fetch once per cycle, reuse a mixed classification keyed by tip and member evidence, and rewrite the held record only when it changes.
- [/] Resuming an unpublished rollback rebuilds the commit it already pinned
  - `scripts/overnight/integrate.py` `rollback`
  - Fix: when the journaled rollback's parent is the fetched tip, push that commit again instead of rebuilding.
- [/] The rollback and its proof hold the whole binary patch in memory
  - `scripts/overnight/integrate.py` `_inverse`, `scripts/lane_bus.py` `_inverse_applies_as`
  - Fix: stream the diff through a bounded temporary file in both, check both exit statuses, share one deadline.
- [/] A rollback requeue rewrites every handoff twice per member under both locks
  - `scripts/lane_bus.py` `_requeue`
  - Fix: make the intent and completion writes proportional to the affected records, or batch same-tip members into shared durable phases.
- [/] A transport retry runs the whole passed pre-push gate again
  - `scripts/overnight/integrate.py` `push`, `_pre_push`
  - Fix: keep the passed gate's content-bound evidence with the pushing phase and reuse it for the same base and candidate.
- [/] A solo rollback proof runs two ancestry checks per recorded pick
  - `scripts/lane_bus.py` `_rollback_proof`
  - Fix: read the pinned range once with one revision walk and check the recorded IDs against it.

- [/] Restarting during the third rebuild resets its budget
  - P2, reconciliation pass at `87dab27e1`, `scripts/overnight/integrate.py:1999-2004`
  - Recommendation: Preserve the rebuild count and member identities across recovery of an interrupted `building` attempt. Interrupt the third rebuild before `built`, resume through `land`, advance main again, and assert that no fourth rebuild starts.
  - Fixed in `c46637855` (the per-handoff rebuild record, Q117), regression `test_a_stop_before_a_rebuilds_first_journal_keeps_its_count`; open until a review pass reads the fix
- [/] A transient Git timeout permanently holds rollback
  - P2, reconciliation pass at `87dab27e1`, `scripts/overnight/integrate.py:2697-2703`
  - Recommendation: Translate timeout and unsettled errors into a tool-specific hold at the sandboxed plan-sync and count-refresh calls. Preserve retryable rollback state for a host Git timeout. Test one Git timeout followed by a successful rollback on the next cycle.
  - Fixed in `f6be74169`, regression `test_a_host_git_timeout_in_the_rollback_is_retried_not_held`; open until a review pass reads the fix
- [/] A fresh mixed verdict never updates the held record
  - P2, reconciliation pass at `87dab27e1`, `scripts/overnight/integrate.py:2273-2275`
  - Recommendation: When a successful recheck leaves a member held, atomically update its record if the classified tip or outcomes changed. Test an initially unreadable pick followed by a mixed result and inspect the persisted file after the cycle exits.
  - Fixed in `f6be74169`, regression `test_a_held_record_follows_a_recheck_on_a_new_tip`; open until a review pass reads the fix
- [/] A FIFO at rebuilds.json hangs live integration
  - P1, round pass at `aaf2b9dc7`, `scripts/overnight/integrate.py:1564-1571`
  - Recommendation: Use the nonblocking regular-file reader already used by read_journal, with an appropriate ledger size bound. Test that a FIFO produces Refused promptly and a subsequent cycle can acquire the lock.
  - Fixed in `ff88baa1f`, regression `test_a_fifo_at_the_rebuild_record_is_refused_without_waiting`; open until a review pass reads the fix
- [/] An excluded handoff can exhaust the surviving candidate’s retries
  - P2, round pass at `aaf2b9dc7`, `scripts/overnight/integrate.py:2585-2591`
  - Recommendation: Derive the built candidate’s retry count from the surviving landing IDs after assembly. Cover A and B selected together, A excluded, and main advancing before B pushes. Assert that B rebuilds and A retains its count.
  - Fixed in `ff88baa1f`, regression `test_a_member_left_out_of_the_candidate_takes_its_spent_rebuilds_with_it`; open until a review pass reads the fix
- [/] A launcher timeout bypasses the gate start marker
  - P2, round pass at `aaf2b9dc7`, `scripts/overnight/integrate.py:2447-2458`
  - Recommendation: Preserve whether run_capped observed the complete first-line marker on exceptional exits. Leave the journal built on a pre-marker timeout or flood. Test both sides of the marker with a solo handoff.
  - Fixed in `ff88baa1f` and `b787dd0c5` (start deadline, output closed unstarted), regressions `test_a_gate_launcher_that_stalls_before_the_hook_leaves_the_batch_built` and `test_a_gate_launcher_that_closes_its_output_unstarted_is_stopped_at_once`; open until a review pass reads the fix
- [/] Malformed ledger values are silently converted into retry decisions
  - P2, round pass at `aaf2b9dc7`, `scripts/overnight/integrate.py:1566-1567`
  - Recommendation: Validate the complete mapping before using it. Require integer counts in the writer’s valid range, exclude booleans, and preserve the original file on refusal. Add a valid-JSON, invalid-count regression.
  - Fixed in `ff88baa1f`, regression `test_a_rebuild_count_the_writer_never_emits_is_refused`; open until a review pass reads the fix

---

> **Deferred:** Removed by the three-lane system (operator 2026-12-14, Q153): the scripted integrator is gone and main lands every handoff by hand; revivable from git history -> XREF: 00-infrastructure/TODO-11-lanes-and-integration.md §61 (item: "The lane code goes: `lanes.py`, `lane_bus.py`, `lane.sh`, `lane-desktop.sh`, `lane_registry.py`, `lane5/`, `mechanics/`, the lane map and registry, their hooks, tests, prompts and docs")

## 36. Live candidates: Git read failures and deadline misclassification

> **Spawned-by:** section 33 (review)

> **User impact:** A failed Git read can reject a valid cherry-picked handoff, and the other findings below, stay in the shipped code until this section lands.

Section 33 (Live candidates: ambiguous handoff records and stamp cost) stopped its review chain (the spiral detector) with these findings open. Filed by `scripts/review_spawn.py`; fix them as one change, not case by case.

- [/] A failed Git read can reject a valid cherry-picked handoff
  - P2, round pass at `0d27b9371`, `scripts/overnight/integrate.py:2037-2045`
  - Recommendation: Propagate a distinct read-failure outcome from the transition reader through the judge. Add a relocated-receipt regression that fails only diff-tree and asserts requeue with zero fix requests. Retain rejection for two successfully read transitions that differ.
  - Fixed in `2fadac9c0` (`_tracked_transition` and `_tracked_sub_run` in `_judge_receipts`, regression `test_host_receipt_judge_diff_tree_failure_requeues_while_mismatch_rejects`); its review is owed.
- [/] The deadline wrapper can misclassify both skipped and completed comparisons
  - P2, round pass at `0d27b9371`, `scripts/overnight/integrate.py:2045-2057`
  - Recommendation: Record exhaustion inside the actual budget-skip branches of _commit_diff and _git_is_ancestor. Add deterministic assertions for crossing the deadline on an uncached comparison and for equal SHAs after expiry.
  - Fixed in `2fadac9c0` (`_proc_calls` skip detection in `_tracked_is_anc` and `_tracked_commit_diff`, regression `test_host_receipt_judge_deadline_skip_and_equal_sha_after_expiry`); its review is owed.

---

> **Deferred:** Removed by the three-lane system (operator 2026-12-14, Q153): the scripted integrator is gone and main lands every handoff by hand; revivable from git history -> XREF: 00-infrastructure/TODO-11-lanes-and-integration.md §61 (item: "The lane code goes: `lanes.py`, `lane_bus.py`, `lane.sh`, `lane-desktop.sh`, `lane_registry.py`, `lane5/`, `mechanics/`, the lane map and registry, their hooks, tests, prompts and docs")

## 37. A handoff that changes an item count still carries its review chain

> **Spawned-by:** root

> **User impact:** a worker section that adds or ticks a checklist item cannot bring its review chain to main, so main stamps it on an opt-out instead of the imported passes (lane-5, TODO-08 section 90, 2026-12-08: 19 passes, clean, not importable).

`integrate-import` carries a chain only when the integrated range makes exactly the worker's change (`review_pin.transition`, a whole-tree `diff-tree`). A worker never edits `todo/implementation-plan.md` (orchestrator-only), but lint Check 37 refuses a main commit whose TODO item counts differ from the plan, so the landing must add a plan row the worker's range does not have, and the transitions differ.

- [/] The comparison ignores `todo/implementation-plan.md` on both sides, because the plan is generated from the TODO files the comparison already reads
  - A difference anywhere else still refuses the import
- [/] `integrate-record --adapted` accepts a commit whose only orchestrator-only path is the plan, synced by `todo-plan.py --sync`
- [/] Regression: a handoff whose section gains an item is picked, the plan synced in the same commit, and the import carries the chain; a range that also changes another file is refused
- [/] The three lane fixes main landed on opt-outs in the 2026-12-08 drain get an Astra round
  - `e624367c9` a spiral-stopped chain hands off with its stop, `c11fea8a2` an adapted landing survives a rebase of main, `bd4d40ced` `integrate-import` returns its rows on both paths
- [/] Commit: `"lanes: a handoff that changes an item count still carries its review chain"`

**Test checkpoint:** the regression passes, and `test_lane_bus_integrator.py` and `test_four_lanes.py` pass from a shell outside the run.

> **Deferred:** Removed with the lane system (operator 2026-12-16, Q160): main builds everything and the code these items name is gone; revivable from git history -> XREF: 00-infrastructure/TODO-11-lanes-and-integration.md §61 (item: "The lane code goes: `lanes.py`, `lane_bus.py`, `lane.sh`, `lane-desktop.sh`, `lane_registry.py`, `lane5/`, `mechanics/`, the lane map and registry, their hooks, tests, prompts and docs")

## 38. Temporary lanes 11 to 13 for focus-plan work, with strict pins

> **Spawned-by:** root

> **User impact:** the run builds one focus-plan row at a time while phases 3 and 8 wait on nothing; three extra lanes take them in parallel (operator, 2026-12-12, `todo/answers.md` Q141).

Temporary: they exist for the focus plan and are removed when its independent phases are done. Lanes 11 to 13 are agy workers on Gemini 4 Neon at medium effort, exactly as lanes 1 to 3. This section builds the lane-system support every temporary lane shares (names, pins, shortcuts, retire); lane 14, the Codex writer for phases 4 and 5, joins on it in section 40. Split on 2026-12-12 because the manifest recommended it (seven work items over two surfaces). Depends on section 16, not 21: a worker's handoff lands through main's integration today, as lanes 1 to 3 do.

- [x] The lane map, the lane scripts, the integrator and the watcher accept lane-11 to lane-14: `TEMP_LANES` in `scripts/lanes.py`, `temporary = true` required on them and only them
  - Lanes 9 and 10 stay outside the lane system: 9 is the watcher's badge, 10 the mechanics session
- [x] Lanes 11 to 13 run `agy --model=gemini-4-neon-medium --effort=medium`, each in `../impossible-os-lane-N` on `lane/lane-N` (`.conclave/lanes.toml`)
- [x] Strict pins: a temporary lane claims only its own focus rows and their review follow-ups, and waits when none is ready (a `pin` list in its lane map entry, never the soft `affinity`)
  - A pin names focus-plan phases, narrowed by TODO files: a row is in it when `todo/focus-plan.md` lists it under a pinned phase
  - claim-next (`waiting-for-pin`, exit 3), claim-section and assign refuse a row outside the pin, rechecked under the bus lock; no other worker takes a live pinned lane's rows
  - 11: phase 3 kernel (`03-memory-concurrency/TODO-06`, `TODO-07`, `02-kernel-core/TODO-08`, `04-drivers-hardware/TODO-02`)
  - 12: phase 3 desktop (`06-desktop-foundation/TODO-03`, `08-graphics-ui/TODO-08`, `09-desktop-shell/TODO-08`, `15-installer-release/TODO-04`)
    - Since 2026-12-13 (Q149) also phase 7, the desktop in the picture, through its eight files (`08-graphics-ui/TODO-04`, `TODO-09` to `TODO-12`, `06-desktop-foundation/TODO-06`, `09-desktop-shell/TODO-09`); lane 14 takes phase 6 after phases 4 and 5
  - 13: phase 8 (`03-memory-concurrency/TODO-01`, `TODO-03`, `TODO-04`, `TODO-05`)
- [x] Desktop shortcuts "Impossible OS Lane 11..13" (`lane-desktop.sh install`) with number badges (`campaign-icon.py number`) and the Neon runner mark
- [x] Removal is one command: `lane.sh retire lane-11..lane-14` stops them, removes clean worktrees and merged branches, shortcuts and map entries
  - Refused while main has the lane's work unsettled; a dirty or detached worktree or a branch main lacks is kept and reported, and the lane stays retiring (no start, claim or setup) until a later retire
- [x] Regression: each lane claims a row in its pin, refuses a ready row outside it and waits; retire removes a clean lane and keeps an unlanded one (`test_four_lanes.py`, `test_lane_lifecycle.py`)
- [x] Commit: `"lanes: temporary lanes 11 to 13 for focus-plan work"`

**Test checkpoint:** `test_four_lanes.py`, `test_lane_lifecycle.py`, `test_lane_bus_integrator.py` and `test_watcher_panes.py` pass through `bosun run --`, and one live start of each lane claims a focus row (the operator starts the lanes).

> **Test runner:** `bosun run -- python3 -m pytest -q scripts/overnight/tests/test_four_lanes.py scripts/overnight/tests/test_lane_lifecycle.py scripts/overnight/tests/test_lane_bus_integrator.py scripts/overnight/tests/test_watcher_panes.py scripts/watcher/tests/test_record.py scripts/tests/test_todo_plan.py scripts/tests/test_todo_fence.py`, all passing.

> **Notes:**
> - Shipped: `TEMP_LANES` and the `temporary`/`pin` map keys (`scripts/lanes.py`), lanes 11 to 13 in `.conclave/lanes.toml`, pinned admission in `scripts/lane_bus.py`, `lane.sh retire`, shortcuts in `scripts/lane-desktop.sh`.
> - A pin is focus-plan phases narrowed by TODO files; the bus reads the focus plan only under the sync's hash certificate, through the writer's own `track_grammar` (`scripts/todo-plan.py`).
> - `todo-plan.py --sync` now certifies every track, refuses malformed table lines, phase-like headings, dead rows, a lost end mark and a lost pinned phase, and places cross-file review follow-ups after their parents.
> - Retire keeps every displaced map (renameat2 exchange into the git directory), never deletes main or a branch main lacks, and holds only the lane's locks for its slow cleanup.
> - Canonical doc: [the sessions page](../../docs/infrastructure/sessions.md); lane 14 is section 40, the lane registry section 39, the deleted-section follow-up section 41.
> **Verified:** 2026-12-12 | commit `72579c319` | 34/34 items | build N/A (scripts and TODO only; lane 10 runs no OS build) | tests 406 passed (bosun: four-lane, lifecycle, integrator, watcher, recorder, todo-plan, todo_fence)
> **Deferred:** [M] An assignment can name a section its TODO file no longer holds (reason: bus-wide, not a pin) -> XREF: 00-infrastructure/TODO-11 §41 (item: "Removing a referenced section leaves its old certificate valid")
> **Deferred:** [L] Retire and focus-plan regressions narrower than the review asked (reason: found after the pass cap) -> XREF: 00-infrastructure/TODO-11 §41 (item: "The pending-handoff regression stops before receipt import and integration")
> **Quality reviewed:** 2026-12-12 | Codex 23x (plan, round, performance, completion) | 14 P1 + 59 P2 + 12 P3 fixed, 4 open (section 41) | scope: N/A (lane tooling; no kernel, boot or UI surface)

- [x] Retirement can delete the only review transcripts for a pending handoff
  - P1, plan pass at `2e2b3b0a9`, `todo/00-infrastructure/TODO-11-lanes-and-integration.md:2027`
  - Recommendation: Refuse destructive retirement while a handoff or recovery operation remains outstanding. Preserve the map, checkout and review evidence until settlement. Test retirement between handoff and receipt import, followed by successful integration.
- [x] File prefixes cannot enforce the assigned focus phases
  - P2, plan pass at `2e2b3b0a9`, `todo/00-infrastructure/TODO-11-lanes-and-integration.md:2021-2025`
  - Recommendation: Resolve pins to explicit focus-plan section identities and follow their Spawned-by ancestry across continuation files. Test that D08 T08 section 2 remains available to builders while lane 12 is live and is refused by lane 12 through all three claim paths.
- [x] Direct claims and assignments can use stale lane liveness
  - P2, plan pass at `2e2b3b0a9`, `todo/00-infrastructure/TODO-11-lanes-and-integration.md:2022`
  - Recommendation: Recompute live ownership and enforce the pin inside each locked claim attempt immediately before admission, including the retry after worker preparation. Test a lane becoming live between preparation and the final claim.
- [x] Retirement leaves a restart window after stop
  - P2, plan pass at `2e2b3b0a9`, `todo/00-infrastructure/TODO-11-lanes-and-integration.md:2027`
  - Recommendation: Serialize retirement with start and recovery through the lifecycle protocol. Publish retirement intent before stopping, revalidate map membership under the start lock, and retain recoverable state until cleanup completes. Test both restart orderings and interrupted retirement.
- [x] The proposed branch deletion does not establish merger into main
  - P2, plan pass at `2e2b3b0a9`, `todo/00-infrastructure/TODO-11-lanes-and-integration.md:2027`
  - Recommendation: Verify the exact branch tip is an ancestor of refs/heads/main before deletion, preserve it on any lookup failure, and ensure the tip has not changed at deletion. Cover an upstream containing commits absent from main.
- [x] Optional map keys allow an unrestricted temporary worker
  - P2, plan pass at `2e2b3b0a9`, `todo/00-infrastructure/TODO-11-lanes-and-integration.md:2018-2021`
  - Recommendation: Require every defined lane 11 through 14 to be a temporary worker with a valid nonempty pin. Reject missing keys, false temporary values and conflicting routing fields. Keep undefined lanes optional.

- [x] Retirement can discard a detached, unmerged checkout
  - P1, plan pass at `4e56c0ff7`, `todo/00-infrastructure/TODO-11-lanes-and-integration.md:2029-2030`
  - Recommendation: Before removal, verify the registered worktree, symbolic HEAD, expected branch and exact tip. Preserve and report detached or mismatched checkouts. Add a regression with a clean detached commit absent from main.
- [x] An assignment can publish after retirement's final bus check
  - P2, plan pass at `4e56c0ff7`, `todo/00-infrastructure/TODO-11-lanes-and-integration.md:2029-2030`
  - Recommendation: Serialize retirement with the worker operation lock and require every publishing attempt to revalidate current map membership and retirement intent. Test an assignment suspended after preparation while retirement completes.
- [x] Setup can recreate a retired worktree and branch
  - P2, plan pass at `4e56c0ff7`, `todo/00-infrastructure/TODO-11-lanes-and-integration.md:2029`
  - Recommendation: Make setup-worktrees acquire the same lifecycle locks, reread membership and refuse retiring lanes before creating or switching a checkout. Cover both execution orderings.
- [x] Successful retirement breaks the shipped-map regression
  - P2, plan pass at `4e56c0ff7`, `todo/00-infrastructure/TODO-11-lanes-and-integration.md:2031-2034`
  - Recommendation: Test the initial three-lane configuration using a fixed fixture. Validate temporary entries conditionally in the mutable repository map and exercise the same validation after individual and complete retirement.
- [x] Shortcut removal can silently fail while retirement reports success
  - P2, plan pass at `4e56c0ff7`, `todo/00-infrastructure/TODO-11-lanes-and-integration.md:2028-2029`
  - Recommendation: Propagate deletion failures, verify shortcut and icon absence, and retain retryable retirement state when desktop cleanup fails. Test a failed deletion followed by a successful retry.

- [x] Sync certifies malformed rows that disappear from pin ownership
  - P2, plan pass at `4e56c0ff7`, `scripts/todo-plan.py:1041-1046`
  - Recommendation: Validate the complete focus-table structure before certification and refuse unparseable table content. Share the validated representation with admission. Add a regression that removes the pipe, runs --sync, and verifies another worker still cannot claim the row.
- [x] CRLF checkout leaves live temporary lanes unable to admit work
  - P2, plan pass at `4e56c0ff7`, `scripts/lane_bus.py:1599-1603`
  - Recommendation: Use the same byte-level certification contract in both paths. Enforce LF for tracks, make sync detect and rewrite noncanonical bytes, and test a CRLF checkout through check, sync and admission.

- [x] A three-cell row without its leading pipe still escapes certification checks
  - P2, plan pass at `4e56c0ff7`, `scripts/todo-plan.py:847-851`
  - Recommendation: Validate every nonblank line within a focus table against a shared table grammar before certification. Add a regression covering a legacy three-cell row without its leading pipe through sync and admission.
- [x] A failed sync publishes a certificate for an invalid section reference
  - P2, plan pass at `4e56c0ff7`, `scripts/todo-plan.py:1079-1085`
  - Recommendation: Collect and reject unresolved track references before publishing any certificate. Add a regression proving that a failed sync leaves the edited focus plan unreadable and blocks competing claims.

- [x] A blank line before a damaged legacy row still releases its pin
  - P2, plan pass at `4e56c0ff7`, `scripts/todo-plan.py:853-861`
  - Recommendation: Reject unparsed section-bearing row fragments outside tables as well. Add an end-to-end regression replacing the leading pipe of a legacy row with a newline and verifying that sync refuses certification and competing claims remain blocked.
- [x] Valid alphanumeric TODO identifiers block worker admission
  - P2, plan pass at `4e56c0ff7`, `scripts/lane_bus.py:1567`
  - Recommendation: Share the writer's reference grammar and file resolution with the reader. Test a certified focus plan containing the existing D10 TA §1 row alongside live numeric pins.

- [x] A row pasted onto a table header escapes certification checks
  - P2, plan pass at `4e56c0ff7`, `scripts/todo-plan.py:845-861`
  - Recommendation: Require complete header and separator matches using a shared grammar in the writer and reader. Reject any box fragment on a non-row line, including a header. Add a regression that moves a real pinned row onto the header, runs sync and verifies that competing admission remains blocked.

- [x] Sync still certifies a damaged legacy row that releases a live pin
  - P2, plan pass at `4e56c0ff7`, `scripts/todo-plan.py:853-862`
  - Recommendation: Reject unparsed section-bearing row fragments outside tables using a shared track grammar. Add a regression that removes the entire leading box cell, syncs and verifies competing admission remains blocked.
- [x] A valid Markdown heading edit blocks every worker while a temporary lane is live
  - P2, plan pass at `4e56c0ff7`, `scripts/lane_bus.py:1564`
  - Recommendation: Share phase-heading parsing between sync and admission, accept supported Markdown whitespace, and reject ambiguous or missing required phase boundaries before certification. Cover the double-space heading through both paths.

- [x] A row pasted onto a phase heading silently loses its pin
  - P2, plan pass at `4e56c0ff7`, `scripts/todo-plan.py:864-867`
  - Recommendation: Apply the row-fragment checks to heading lines before accepting them. Add a regression that joins a real pinned row to its heading and verifies that sync refuses certification.
- [x] Leading whitespace on a valid Markdown heading disables worker admission
  - P2, plan pass at `4e56c0ff7`, `scripts/todo-plan.py:848`
  - Recommendation: Recognize Markdown's permitted zero to three leading spaces on phase headings and reject ambiguous phase-like headings before certification. Exercise the indented phase 8 heading through sync and lane admission.

- [x] Sync certifies a missing pinned phase after an ordinary heading edit
  - P2, plan pass at `4e56c0ff7`, `scripts/todo-plan.py:848-866`
  - Recommendation: Validate the required focus phases before certification and reject ambiguous phase headings that would inherit the preceding phase. Add an end-to-end regression removing the dot from the existing phase 8 heading and verifying that sync refuses certification.

- [x] Sync certifies a missing pinned phase when its heading gains a label
  - P2, plan pass at `4e56c0ff7`, `scripts/todo-plan.py:865-874`
  - Recommendation: Validate the configured pinned phases against the parsed focus plan before certification and during --check. Share that validation with admission. Add a regression using the labelled phase 8 heading and verify sync refuses to certify it.

- [x] [plan-delivery] Retirement can report success while leaving a desktop shortcut installed
  - P2, completion pass at `72579c319`, `scripts/lanes.py:3134-3145`
  - Recommendation: Distinguish a host with no Windows desktop from an unavailable desktop dependency. Keep retirement retryable when removal cannot be verified, and test PowerShell becoming unavailable after installation.
- [x] [plan-delivery] Reserved lanes 9 and 10 remain admissible as workers
  - P2, completion pass at `72579c319`, `scripts/lanes.py:172-175`
  - Recommendation: Reject lane-9 and lane-10 in map validation and add negative tests for both reserved names. This does not require implementing the section 39 registry.
- [x] [record] Section 41 still describes resolved findings as outstanding
  - P3, completion pass at `72579c319`, `todo/00-infrastructure/TODO-11-lanes-and-integration.md:2165-2179`
  - Recommendation: Update the current impact and scope to identify the one remaining deleted-section issue. Preserve the historical spiral-stop count separately.
## 39. Every lane, 1 to 16, is known to the integrator and the watcher

> **Spawned-by:** root

> **User impact:** today the watcher sees only main and lanes 1 to 8, and the integrator lands only lane-system handoffs, so lane 10, lane 14's session and the SDK and Brand campaigns run unwatched (operator, 2026-12-12, `todo/answers.md` Q142).

One registry names every lane by number, and the integrator and the watcher both read it. The numbers: 1 to 8 and 11 to 14 are OS lane-system lanes, 9 is the watcher, 10 the mechanics session, 15 the Impossible SDK campaign and 16 the Impossible Brand campaign, each of which commits to its own repository.

- [x] One registry lists lanes 1 to 16 with their kind, engine, repository and tmux session: `scripts/lane_registry.py` merges the lane map with `.conclave/registry.toml`
- [x] The watcher records and steers every registered lane (`record.py`, `check.sh`, `panes.py`, `steer.sh`), including lane 10, lane 14's session and lanes 15 and 16
  - 15 and 16 are read from their own repositories' run state; the watcher never commits there
- [x] The integrator lands handoffs from every OS lane-system lane, 1 to 8 and 11 to 14 (it follows the lane map; lane 14 joins the map in section 40)
  - Lane 10 and lane 14's session register as handoff sources once they hand off instead of pushing
- [x] Desktop shortcut badges follow the registry's numbers
- [x] Regression: a lane added to the registry shows in the watcher's digest and can be steered; an unregistered session is refused by `steer.sh`
- [x] Commit: `"lanes: every lane, 1 to 16, is known to the integrator and the watcher"`

**Test checkpoint:** `test_watcher_panes.py`, `scripts/watcher/tests/test_record.py` and `test_lane_bus_integrator.py` pass through `bosun run --`, and the watcher's digest lists all sixteen numbers.

> **Test runner:** `bosun run -- python3 -m pytest -q scripts/overnight/tests/test_watcher_panes.py scripts/watcher/tests/test_record.py scripts/overnight/tests/test_lane_bus_integrator.py scripts/overnight/tests/test_lane_lifecycle.py scripts/tests/test_lane_registry.py` (all pass)

> **Notes:**
> - Shipped `.conclave/registry.toml` and `scripts/lane_registry.py`: one row per number 1 to 16 from the lane map and the registry; retired and missing numbers show.
> - The watcher resolves each writer's whole identity once (`panes.py --resolve`), and `steer.sh` counts a Claude delivery only when the box read empty, then exactly the steer, then empty.
> - Launchers and `lane.sh session-start` record the writer pane in the command that makes the session; lane 5's two writers refuse to run together under the lane lock.
> - Campaign heartbeat nudges in the SDK and Brand repositories are not serialized with steers: section 42.

> **Verified:** 2026-12-12 | commit `1d6d1b41a` | 18/18 items, 2 findings moved to section 42 | build N/A (scripts and TODO only; lane 10 runs no OS build) | tests 469 passed on `0626365e6` (bosun: watcher panes, recorder, integrator, lifecycle, four-lane, stop recovery, registry); watcher panes 52 passed on `1d6d1b41a`
> **Deferred:** [M] A stop during the final log can write two conflicting records (reason: found after the pass cap) -> XREF: 00-infrastructure/TODO-11 §42 (item: "Cancellation during final logging produces conflicting records")
> **Deferred:** [M] An expired deadline reports an Enter that never ran (reason: found after the pass cap) -> XREF: 00-infrastructure/TODO-11 §42 (item: "An expired deadline reports an Enter that never ran")
> **Accepted:** [M] Campaign heartbeat nudges bypass the steering lock (reason: the nudges live in the SDK and Brand repositories) -> XREF: 00-infrastructure/TODO-11 §42 (item: "Campaign heartbeat nudges bypass the steering lock")
> **Quality reviewed:** 2026-12-12 | Codex 24x (2 plan, 11 round, 6 performance, 2 completion, 3 reconciliation) | 86 of 89 findings fixed, 3 open (section 42); the last fix (`1d6d1b41a`, one open for the steering log) came after the caps were spent and is reviewed in section 42 | scope: N/A (lane tooling; no kernel, boot or UI surface)

- [x] Brand runs on a different tmux server
  - P2, plan pass at `e50eb84ac`, `todo/00-infrastructure/TODO-11-lanes-and-integration.md:2150-2151`
  - Recommendation: Resolve each campaign using its own launcher socket and recorded tmux_session. Test Brand on its named server with a same-named decoy on the default server.
- [x] Retiring a temporary lane invalidates the entire registry
  - P2, plan pass at `e50eb84ac`, `todo/00-infrastructure/TODO-11-lanes-and-integration.md:2149`
  - Recommendation: Represent retired numbers explicitly or permit absent temporary lanes after retirement. Test retirement followed by registry listing, digest generation and steering of a surviving lane.
- [x] The current Codex lane 5 is excluded from monitoring
  - P2, plan pass at `e50eb84ac`, `todo/00-infrastructure/TODO-11-lanes-and-integration.md:2150`
  - Recommendation: Model the current alternative execution modes under one lane number, select the active writer and its worktree consistently, and refuse ambiguous simultaneous ownership. Cover Codex and Gemini fallback separately.
- [x] Session name and process allowlist do not identify the writer
  - P2, plan pass at `e50eb84ac`, `todo/00-infrastructure/TODO-11-lanes-and-integration.md:2150`
  - Recommendation: Record the writer pane at launch for standalone sessions and resolve campaign writers through their launcher-owned identity. Refuse missing or ambiguous ownership. Test an eligible operator split surviving the original writer.
- [x] The actual watcher digest still omits inactive and unresolved entries
  - P2, plan pass at `e50eb84ac`, `todo/00-infrastructure/TODO-11-lanes-and-integration.md:2155-2158`
  - Recommendation: Render one status row per registry entry in check.sh, including stopped, unavailable and unresolved states. Exercise the actual digest with missing sessions and unavailable campaign state.
- [x] The watcher instructions still restrict steering to three workers
  - P2, plan pass at `e50eb84ac`, `todo/00-infrastructure/TODO-11-lanes-and-integration.md:2150-2151`
  - Recommendation: Update the watcher skill to consume registered targets and distinguish OS workers, standalone sessions, the watcher itself and external campaigns. Keep campaign steering within each campaign's own work source.

- [x] Claude-specific delivery verification can falsely acknowledge Codex steers
  - P2, plan pass at `e50eb84ac`, `todo/00-infrastructure/TODO-11-lanes-and-integration.md:2150-2151`
  - Recommendation: Define engine-specific delivery verification with separate sent, unsent and unknown outcomes. Refuse to acknowledge failed captures or unrecognised screens. Test retained and submitted Codex input and a failed capture.
- [x] Lane 5 ownership can change between resolution and delivery
  - P2, plan pass at `e50eb84ac`, `todo/00-infrastructure/TODO-11-lanes-and-integration.md:2166-2168`
  - Recommendation: Coordinate both launch paths and delivery through the same lane-5 ownership lock. Recheck both identities under that lock immediately before sending, and test a writer transition between initial resolution and delivery.
- [x] Missing permanent entries are silently classified as retired
  - P2, plan pass at `e50eb84ac`, `todo/00-infrastructure/TODO-11-lanes-and-integration.md:2149-2151`
  - Recommendation: Limit implicit retirement to eligible temporary lanes. Report missing required registrations as configuration errors or unresolved rows while preserving monitoring of valid entries. Test omission of a permanent campaign alongside legitimate temporary-lane retirement.

- [x] [plan-delivery, record] A wrapped screen still acknowledges two different instructions: a row reaching the box edge is never a match (`panes._wrapped_equal`)
  - P2, completion pass at `740c5920c`, `scripts/watcher/panes.py:427-431`
  - Recommendation: Preserve reliable wrap information or refuse ambiguous boundaries. Add a negative regression using the same full-width screen for both messages and reopen the section 42 item until it passes.
- [x] [plan-delivery] A failed capture after Enter reports an already submitted steer as undelivered: it is now submitted, unverified (exit 3, logged)
  - P2, completion pass at `740c5920c`, `scripts/watcher/steer.sh:106-115`
  - Recommendation: Once Enter succeeds, classify subsequent capture or box-parser failures as submitted, unverified. Log the outcome, return 3 and update the regression to distinguish pre-submission failures.
- [x] [plan-delivery] Literal lane messages matching the pane placeholder are silently changed: `life_send` puts the pane only in target positions
  - P2, completion pass at `740c5920c`, `scripts/lanes.py:3753-3757`
  - Recommendation: Construct the tmux argument list with the actual pane ID in target positions only. Add literal delivery regressions for `{pane}` and `{pane};`.

- [x] [plan-delivery, record] Wide characters defeat the wrapped-input safeguard: the edge is measured in terminal columns (`panes._cols`)
  - P2, completion pass at `aed1fb14b`, `scripts/watcher/panes.py:428-432`
  - Recommendation: Measure terminal display columns or refuse ambiguous non-ASCII wrapping. Add a regression with a full-width Unicode row and both candidate instructions.
- [x] [plan-delivery] Exhausted Enter retries report an uncertain submission as undelivered: any Enter that went in makes the end submitted, unverified
  - P2, completion pass at `aed1fb14b`, `scripts/watcher/steer.sh:104-116`
  - Recommendation: Track whether any Enter succeeded. Log and return submitted, unverified with exit 3 whenever delivery subsequently remains uncertain. Test retry exhaustion and failure of a subsequent Enter.
- [x] [plan-delivery, record] A blank live pane consumes the next digest row: every row ends (`scripts/watcher/digest-rows.sh`, tested)
  - P2, completion pass at `aed1fb14b`, `scripts/watcher/check.sh:27-34`
  - Recommendation: Always terminate each live row, using an explicit empty-pane status when filtering leaves no text. Exercise check.sh with a blank live pane followed by a retired or unavailable lane and assert separate rows for all sixteen numbers.

- [x] Unicode width undercount still permits false delivery acknowledgement: a wrapped row with any non-ASCII character never matches
  - P2, reconciliation pass at `39cd3f646`, `scripts/watcher/panes.py:418-420`
  - Recommendation: Use terminal-compatible display widths or conservatively reject ambiguous Unicode wrapping. Add a regression covering the reproduced row and both candidate instructions.
- [x] Cancellation after Enter loses the uncertain submission record: a signal after the first Enter records submitted, unverified (exit 3)
  - P2, reconciliation pass at `39cd3f646`, `scripts/watcher/steer.sh:104-118`
  - Recommendation: Handle catchable termination signals during submission and verification through a shared finalizer that records an uncertain submission exactly once and returns exit 3 after Enter succeeds. Add a cancellation regression.

- [x] Cancellation still bypasses submission logging: the stop trap is set from the start and a dispatched Enter counts, so a stop inside it or after records once
  - P2, reconciliation pass at `4582a43a1`, `scripts/watcher/steer.sh:106-123`
  - Recommendation: Install cancellation handling before dispatching Enter, track an in-flight submission, and route cancellation and normal completion through one guarded finalizer. Test cancellation during dispatch and finalization.
- [x] A signal during an Enter retry logs the wrong instruction: every outcome logs the saved steer text (`TEXT`), never a function's argument
  - P2, reconciliation pass at `4582a43a1`, `scripts/watcher/steer.sh:110`
  - Recommendation: Save the original instruction in a named variable before entering any delivery function and use it in the shared finalizer. Assert the exact logged instruction when cancelling a retry.


## 40. Lane 14 joins the lane system: a Codex writer reviewed by Astra, with the Neon plan look

> **Spawned-by:** section 38 (split)

> **User impact:** lane 14 builds focus phase 4 as a lane-system worker, handing off through main instead of pushing beside it (operator, 2026-12-12, `todo/answers.md` Q141); phase 5, the SDK import, stays with main until section 46 (Q147).

Lane 14 ran as a standalone Codex session (`scripts/lane14/lane14.sh`, now retired); this section moved it into the lane system on the support section 38 builds. It writes with Codex (`gpt-6.3-astra`, medium effort, workspace-write in its own worktree), is reviewed by Astra like every section, and `plan-advice.sh` gives it the Neon plan look (operator, 2026-12-12). The Codex writer was tried on 2026-12-04 and removed (2531384d1, reverting 85ae2af5f and 8ce38a173): start from that code and record what differs this time.

- [x] Lane 14's map entry, a temporary lane pinned to phase 4 (`08-graphics-ui/TODO-01`, `TODO-03`, `TODO-04`, `TODO-07`, `09-desktop-shell/TODO-02`)
  - Phase 5, the SDK import, edits orchestrator-only files and stays with main until section 46 (`todo/answers.md` Q147)
- [x] Lane 14 runs Codex as its writer under the lane lifecycle (start, stop, idle, recovery, steer): `lanes.py` engine `codex`, recorded at start, idle by its own pane, no Alt+M; a start refuses while the standalone session runs
- [x] Shortcut "Impossible OS Lane 14" with its number badge and the Codex runner mark (`lane-desktop.sh` reads the engine); `scripts/lane14/` and its prompt retire into the lane system
- [x] Regression: lane 14 starts, claims a pinned row, hands off and lands through main
- [x] Lane 5 joins the same way: moved to section 45 (its engine as one line of the map needs a model per engine and claims after its pile)
- [x] Commit: `"lanes: lane 14 writes with Codex in the lane system"`

**Test checkpoint:** `test_four_lanes.py`, `test_lane_lifecycle.py`, `test_lane_bus_integrator.py`, `test_watcher_panes.py` and `test_lane_registry.py` pass through `bosun run --`.

- [x] Retiring the registry entry removes detection of the running standalone lane 14: the start probes `impossible-os-lane-14` and refuses a detached checkout holding loose commits
  - P1, plan pass at `4686766ae`, `scripts/lanes.py:2931-2937`
  - Recommendation: Explicitly detect the legacy session before checkout preparation and refuse migration while it runs. Preserve unpublished detached commits before switching branches. Test both a live legacy writer and a stopped writer with unpublished commits.
- [x] Switching lane 5’s engine alone retains the wrong model: moved to section 45
  - P2, plan pass at `4686766ae`, `.conclave/lanes.toml:149-152`
  - Recommendation: Resolve engine-specific model defaults for lane 5, validate the selected pair before arming, and record the resolved pair. Test fresh starts in both directions and recovery after a map switch.
- [x] Lane 5 cannot claim the required ready rows after clearing review debt: moved to section 45
  - P2, plan pass at `4686766ae`, `scripts/lane_bus.py:1891-1902`
  - Recommendation: Implement lane 5’s ordered selection and ownership exclusions in the bus, including consistent explicit-claim and assignment checks. Test debt-first selection, eligible fallback rows, excluded rows and the Gemini fallback.
- [x] The proposed registry migration leaves a shipped regression test failing: `test_lane_registry.py` asserts lane 14 is one Codex lane
  - P3, plan pass at `4686766ae`, `scripts/tests/test_lane_registry.py:31-38`
  - Recommendation: Update the shipped-registry assertions to require one mapped writer each for lanes 5 and 14, retain the generic duplicate-session coverage, and include this suite in the checkpoint.

- [x] Every worker admission (claim-next, claim-section, assign) refuses a row whose section names an orchestrator-only file, whatever paths it was given (`_protected_row`; completion pass)
- [x] Lane 14's regression runs through integrate-done: the landed record, its claim released and its `landed` message (completion pass)
- [x] Section 40's overview names phase 4 only, the phase 5 deferral (Q147) and the retired standalone launcher (completion pass)

- [x] A worker is refused a row whose TODO file the primary checkout cannot read (`_protected_row` fails closed; a readable file without the section holds no protected text; reconciliation pass)
- [x] Lane 14 starts through the lifecycle with the fake Codex writer and claims its phase 4 row (`test_lane_14_starts_as_a_codex_lane_and_claims_its_phase_4_row`; reconciliation pass)

- [x] The section index raises when the file cannot be stat-ed, read or decoded, so an empty index always means a file read (`_section_index`; reconciliation pass)

- [x] The unreadable-file regression fails only the index's own stat, so claim-next reaches admission on Python 3.11, 3.12 and 3.14 (reconciliation pass)

- [x] A claim's worktree check resolves the lane's worktree against the primary checkout, as the map defines it (`_lane_worktree`; closing reconciliation pass)
- [x] `_prepare_worker` resolves the worktree once and uses that path for the reset check, the verification and the record (closing reconciliation passes 1 and 2)

- [x] The landed-reset check reads the same primary-relative worktree the claim verifies and records (`_pending_worker_reset`; closing reconciliation pass 2)

> **Test runner:** `bosun run -- python3 -m pytest -q scripts/overnight/tests/test_watcher_panes.py scripts/overnight/tests/test_lane_bus_integrator.py scripts/overnight/tests/test_lane_lifecycle.py scripts/overnight/tests/test_four_lanes.py scripts/overnight/tests/test_lane_stop_recovery.py scripts/tests/test_lane_registry.py` (all pass)

> **Notes:**
> - Lane 14 is a lane-system worker writing with Codex (`engine = "codex"` in `.conclave/lanes.toml`), pinned to focus phase 4; `lane.sh start lane-14` starts it, `scripts/lane14/` retired.
> - `lanes.py` records the engine at start, runs Codex in its workspace-write sandbox, judges idleness by its own pane and sends Alt+M only to agy; a start refuses while the standalone session runs or the worktree holds unpublished commits.
> - Every admission (claim-next, claim-section, assign) decides inside its locked attempt from one current view of the primary checkout and lane map: protected rows refused (`_protected_row`, Q147), leases inferred strictly through `todo_fence`, the published branch and worktree the ones verified.
> - Phase 5 (the SDK import) stays with main until section 46; lane 5's engine and claims are section 45.
> **Verified:** 2026-12-13 | commit `1ce13639f` | 20/20 items, 2 plan findings moved to section 45 | build N/A (scripts and TODO only; lane 10 runs no OS build) | tests 484 passed on `1ce13639f` (bosun: watcher panes, integrator, lifecycle, four-lane, stop recovery, registry)
> **Deferred:** [M] Lane 5 keeps the wrong model when only its engine switches (reason: lane 5 is its own section) -> XREF: 00-infrastructure/TODO-11 §45 (item: "A lane may name a model per engine" at line 2722)
> **Deferred:** [M] Lane 5 cannot claim ready rows after its review debt (reason: lane 5 is its own section) -> XREF: 00-infrastructure/TODO-11 §45 (item: "Lane 5's claims: its pile" at line 2723)
> **Quality reviewed:** 2026-12-13 | Codex 22x (1 plan, 12 round, 1 performance, 1 completion, 7 reconciliation, the last 3 closing passes after the cap) | 44 of 46 findings fixed, 2 moved to section 45; the last closing reconciliation clean on `1ce13639f`; the one performance pass read `06b4105ab` (its five findings fixed), and the later admission fixes were read by rounds 8 to 12 and the closing passes, not by a second performance pass (caps spent) | scope: N/A (lane tooling; no kernel, boot or UI surface)
## 41. Review follow-up: Temporary lanes 11 to 13 for focus-plan work, with strict pins

> **Spawned-by:** section 38 (review)

> **User impact:** the plan sync could certify a cut-short focus plan, and the watcher can log a steer that never reached its session.

Section 38 (Temporary lanes 11 to 13 for focus-plan work, with strict pins) stopped its review chain (the spiral detector) with findings open after its last passes. Five of them have fixes that landed after the passes ran (each says where); the owed round and performance pass confirms them. The rest: the deleted-section assignment and three test-depth items from the completion pass.

- [/] A Markdown row without its optional leading pipe silently loses its pin (ended with the lane system, section 61: the code it names is gone)
  - P2, round pass at `4e56c0ff7`, `scripts/lane_bus.py:1607-1613`
  - Recommendation: Parse focus table rows consistently with the track writer, or reject unrecognized nonblank lines within a focus table. Add a regression for a row missing its leading pipe.
  - Fix landed in section 38 (`72579c319`): one certified grammar; unreviewed until the owed pass below reads it
- [/] Removing a referenced section leaves its old certificate valid (ended with the lane system, section 61: the code it names is gone)
  - P2, plan pass at `4e56c0ff7`, `scripts/todo-plan.py:1093-1096`
  - Recommendation: Make admission verify that certified references still resolve to current sections, or bind certification to the relevant section inventory and invalidate it when that inventory changes. Test deleting a referenced section without editing the certified track, then running sync and attempting assignment.
  - Moved from section 38: an assignment naming a section that no longer exists is the bus's behaviour for any section, not a pin's; `assign` and `claim-section` should refuse a section the TODO file does not hold
- [/] [plan-delivery] The pending-handoff regression stops before receipt import and integration (ended with the lane system, section 61: the code it names is gone)
  - P3, completion pass at `72579c319`, `scripts/overnight/tests/test_lane_lifecycle.py:1702-1712`
  - Recommendation: Exercise an actual handoff with review evidence, attempt retirement, then complete receipt import and integration and verify that the original evidence survives.
- [/] [plan-delivery] Retirement regressions omit the promised upstream and restart orderings (ended with the lane system, section 61: the code it names is gone)
  - P3, completion pass at `72579c319`, `scripts/overnight/tests/test_lane_lifecycle.py:1676-1688`
  - Recommendation: Add the upstream-ahead-of-main case and deterministic lifecycle tests for a start waiting behind retirement and retirement waiting behind a start, including interruption after publishing retirement intent.
- [/] [record] Checked certification regressions overstate end-to-end coverage (ended with the lane system, section 61: the code it names is gone)
  - P3, completion pass at `72579c319`, `todo/00-infrastructure/TODO-11-lanes-and-integration.md:2081-2126`
  - Recommendation: Add a shared sync-to-admission regression covering malformed rows, heading edits, CRLF and the existing lettered TODO reference, or accurately record which narrower checks were performed.
- [/] A round and a performance pass are owed on section 38's completion fixes (`b088914a6`: the retire shortcut exit on WSL, the reserved lane names) (ended with the lane system, section 61: the code it names is gone)
  - Section 38 spent its pass cap and closing passes; review these two changes here before anything else in this section

- [/] [plan-delivery] Retirement can report success while leaving a desktop shortcut installed (ended with the lane system, section 61: the code it names is gone)
  - P2, completion pass at `72579c319`, `scripts/lanes.py:3134-3145`
  - Recommendation: Distinguish a host with no Windows desktop from an unavailable desktop dependency. Keep retirement retryable when removal cannot be verified, and test PowerShell becoming unavailable after installation.
  - Fix landed in `b088914a6`, unreviewed until the owed pass below reads it: on WSL a missing PowerShell is a failed removal, so retire retries (test_lane_desktop_remove_one_never_reads_a_damaged_map)
- [/] [plan-delivery] Reserved lanes 9 and 10 remain admissible as workers (ended with the lane system, section 61: the code it names is gone)
  - P2, completion pass at `72579c319`, `scripts/lanes.py:172-175`
  - Recommendation: Reject lane-9 and lane-10 in map validation and add negative tests for both reserved names. This does not require implementing the section 39 registry.
  - Fix landed in `b088914a6`, unreviewed until the owed pass below reads it: parse_map refuses lane-9 and lane-10 (test_lanes_9_and_10_are_reserved_and_never_in_the_map)
- [/] Lane 10 and lane 14 restarts keep unpushed commits: a clean detached HEAD moves to origin/main only when origin/main contains it (XREF: 02-kernel-core/TODO-12 section 43) (ended with the lane system, section 61: the code it names is gone)

Folded 2026-12-24: the one item about `steer.sh` is in section 42 and the other two are in section 59, both word for word. What stays here ended with the lane system.

> **Deferred:** Removed with the lane system (operator 2026-12-16, Q160): main builds everything and the code these items name is gone; revivable from git history -> XREF: 00-infrastructure/TODO-11-lanes-and-integration.md §61 (item: "The lane code goes: `lanes.py`, `lane_bus.py`, `lane.sh`, `lane-desktop.sh`, `lane_registry.py`, `lane5/`, `mechanics/`, the lane map and registry, their hooks, tests, prompts and docs")

---

## 42. Review follow-up: Every lane, 1 to 16, is known to the integrator and the watcher

**Release:** later

> **Spawned-by:** section 39 (review)
> **Spawned-by:** section 38 (review)

> **User impact:** Campaign heartbeat nudges bypass the steering lock, and the other findings below, stay in the shipped code until this section lands.

Section 39 (Every lane, 1 to 16, is known to the integrator and the watcher) stopped its review chain (the spiral detector) with these findings open. Filed by `scripts/review_spawn.py`; fix them as one change, not case by case.

- [ ] Campaign heartbeat nudges bypass the steering lock
  - P2, round pass at `10a29ae25`, `scripts/watcher/steer.sh:47-59`
  - Recommendation: Coordinate watcher steering and campaign heartbeat nudges through a shared per-writer delivery lock. Recheck eligibility after acquiring it and exercise both callers concurrently.
- [x] Wrapped input still accepts two different instructions as identical: a shorter row is a word wrap taking one space, a row at the box edge is never a match (`panes._wrapped_equal`), fixed with section 39
  - P2, round pass at `10a29ae25`, `scripts/watcher/panes.py:371-379`
  - Recommendation: Preserve actual wrapping information during capture or refuse ambiguous boundaries. Add negative assertions that the same wrapped screen cannot acknowledge two different requested messages.
- [x] A timed-out session creation can conceal a running writer: a lost reply asks for absence and reports the writer may run; a running session needs its recorded pane (`lanes.life_session_start`), fixed with section 39
  - P2, round pass at `10a29ae25`, `scripts/lanes.py:2980-2997`
  - Recommendation: Treat an inconclusive creation result as unknown ownership, report the stop-and-restart recovery explicitly, and validate registration on the existing-session path. Test a timeout after server-side creation while preserving the lifecycle deadline.
- [x] A trailing semicolon changes the submitted instruction: trailing semicolons go as hex keys in `steer.sh` and `lane.sh send`, fixed with section 39
  - P2, round pass at `10a29ae25`, `scripts/watcher/steer.sh:54-56`
  - Recommendation: Escape trailing semicolons for tmux's own command parser on every literal delivery path, preserving existing backslashes. Verify the exact received bytes with a real tmux pane regression.

- [ ] Cancellation during final logging produces conflicting records
  - P2, reconciliation pass at `0626365e6`, `scripts/watcher/steer.sh:34-43`
  - Recommendation: Serialize finalization by deferring cancellation while committing the chosen outcome. Check the append result and add a regression that interrupts timestamp lookup and asserts exactly one consistent record.
- [ ] An expired deadline reports an Enter that never ran
  - P2, reconciliation pass at `0626365e6`, `scripts/watcher/steer.sh:123-132`
  - Recommendation: Mark submission in flight after the deadline check and immediately before dispatch. Preserve uncertainty once an earlier Enter was attempted. Add a regression for deadline exhaustion immediately before the first Enter.
- [ ] Review the steering-log fix made after the caps were spent
  - `1d6d1b41a`: `steer.sh` opens `steering.log` once without blocking and writes only to a regular file; it has a regression but no Astra pass

- [ ] `steer.sh` logs a delivery only on a confirmed submit: a failed pane capture or inspector error is indeterminate (XREF: 02-kernel-core/TODO-12 section 43)

---

## 43. New SDK needs never block a commit

> **Spawned-by:** root

> **User impact:** on 2026-12-12 every commit on main was refused twice, until a person filed the SDK's new needs by hand (operator, 2026-12-12, `todo/answers.md` Q144).

- [x] Lint Check 42 (needs) warns on a need no section builds instead of failing the commit (`scripts/lint.sh`)
- [x] A job runs `scripts/imports.py --file-needs` within minutes of the SDK adding a need, and commits and pushes the filing under the push lock (`scripts/imports_needs_job.py`, `scripts/watcher/watcher.sh`)
- [x] Regression: a new SDK need leaves `scripts/lint.sh` passing, and the job files it once (no second filing when one exists) (`scripts/tests/test_imports.py`, `scripts/overnight/tests/test_four_lanes.py`)
- [x] Commit: `"imports: new SDK needs never block a commit; a job files them"`

**Test checkpoint:** a fixture SDK need not yet filed leaves `scripts/lint.sh` at exit 0 with a warning, and one job run files it as a section with its import and plan rows.

- [x] [plan-delivery] Relocated tier dependencies silently change ownership (`_add_io_dependency` appends cross-file deps after local ones, verified with `scripts/todo-graph/build.py`)
  - P2, completion pass at `b3d4ddd9e`, `scripts/imports.py:614-617`
  - Recommendation: Append the qualified dependency after existing dependencies and assert the resulting dependency groups with the real graph parser.
- [x] [plan-delivery] Supported six-column owner tables lose the new dependency (`_add_io_dependency` locates `Depends On` and `Section`/`Deliverable` columns for 5- and 6-column tables)
  - P2, completion pass at `b3d4ddd9e`, `scripts/imports.py:615-621`
  - Recommendation: Locate the owner row and dependency column using the repository's structural table parser. Require exactly one successful update and cover both supported layouts.
- [x] [plan-delivery] Scheduled publication depends on the primary checkout being available (`run_locked` pushes from the clean isolated worktree via `_push_target_for_worktree`)
  - P2, completion pass at `b3d4ddd9e`, `scripts/imports_needs_job.py:669-677`
  - Recommendation: Run publication gates against the isolated filing candidate while preserving the verified remote destination and push lock. Add a regression using the real pre-push ownership check with a dirty, active primary checkout.
- [x] [record] Normal integration would orphan all four section 43 items (all body checklist items marked `[x]` here so stamping leaves zero orphaned items)
  - P2, completion pass at `b3d4ddd9e`, `todo/00-infrastructure/TODO-11-lanes-and-integration.md:2388-2391`
  - Recommendation: Mark the verified body items complete after resolving the delivery gaps, retain the normal integration stamp workflow, and verify that the stamped section has zero orphaned items.

> **Test runner:** `bosun run -- python3 -m pytest -q scripts/tests/test_imports.py scripts/overnight/tests/test_four_lanes.py` (all pass)

> **Notes:**
> - What shipped: Check 42 (`scripts/lint.sh`) warns on exit 1 (unfiled needs) without failing commits, keeps exit > 1 as an error, and avoids SIGPIPE via `awk`.
> - How it runs: `scripts/imports_needs_job.py` fetches SDK/OS refs, acquires `integrate.py push-lock`, files in an isolated worktree under a subreaper supervisor, and pushes from the clean worktree every 3 minutes via `watcher.sh`.
> - Scanner updates: `scripts/imports.py` prefers primary `.git` checkouts over linked worktrees, supports `--strict-sdk`/`--sdk-only`, and preserves cross-file tier dependencies across 5- and 6-column tables.
> - Canonical docs: updated `docs/infrastructure/todo-metadata.md`, `docs/services/program-needs.md`, and `todo/10-platform-services/TODO-13-program-needs.md`; full automated source imports remain in section 44.

- [x] [plan-delivery] Supported five-column tables still reject relocated tier owners (`_add_io_dependency` uses `scripts/todo-graph/build.py`'s `extract_implementation_order` directly)
  - P2, reconciliation pass at `6b207d080`, `scripts/imports.py:587-600`
  - Recommendation: Use the structural graph parser's section-number resolution and source row coordinates, retaining the exactly-one-match requirement. Add a regression using the live Step/Section/Dependency layout.
- [x] [repair-integration] The isolated push can use a different destination from the verified fetch (`run_locked` re-verifies `_check_single_destination(wt, remote) == verified_remote_url` before pushing)
  - P2, reconciliation pass at `6b207d080`, `scripts/imports_needs_job.py:453-463`
  - Recommendation: Bind publication to the verified destination across both checkout contexts. Check the effective push destination in the isolated worktree before publishing and refuse any mismatch or fan-out. Add a regression with a worktree-specific conditional Git configuration.

- [x] [repair-integration] Relative remote resolution can bypass the worktree destination check (`_verify_worktree_push_target` checks `ls-remote --get-url` and `url.*.(push)?insteadof` on the resolved push target)
  - P2, reconciliation pass at `7e8539ab1`, `scripts/imports_needs_job.py:685-693`
  - Recommendation: Verify the effective push destination of the exact argument passed to git push against the canonical fetched destination, including URL rewriting. Add a regression combining the existing relative-remote fixture with a worktree-specific absolute-path rewrite and assert that neither repository is updated.

- [x] [repair-integration] Empty pushInsteadOf prefixes bypass destination verification (`_verify_worktree_push_target` now rejects every matching prefix including empty `""`)
  - P2, reconciliation pass at `a2947dc12`, `scripts/imports_needs_job.py:483-492`
  - Recommendation: Remove the truthiness requirement on prefix and reject every matching rewrite, including the empty prefix. Extend 6n with identical explicit relative fetch and push URLs and a worktree-specific empty pushInsteadOf rule, asserting failure and unchanged destination refs.

- [x] [repair-adversarial] Empty-prefix regression can pass without the repair (P3 accepted: Astra approved `fc00003cf` after verifying the old verifier accepted and the repaired verifier rejected the empty prefix)
  - P3, reconciliation pass at `fc00003cf`, `scripts/tests/test_imports.py:1507-1514`
  - Recommendation: Assert the specific rewrite-rejection diagnostic or directly exercise _verify_worktree_push_target and require its matching-rule exception. Confirm the regression fails against a2947dc12 and passes against fc00003cf.

> **Verified:** 2026-12-13 -- `python3 -m pytest -q scripts/tests/test_imports.py scripts/overnight/tests/test_four_lanes.py` (158 passed, 0 failed) on `fc00003cf`; rebased cleanly onto `origin/main` as `b5e9b5d4d` with `scripts/tests/test_imports.py` (40 passed), `scripts/todo-graph/build-and-validate.sh` (10/10 passed), and full-repo `scripts/lint.sh` (0 errors).
> **Quality reviewed:** 2026-12-13 -- Astra four-pass review chain (plan, round, performance clean at `11b61d255`, completion, reconciliation approve at `fc00003cf`, HIGHEST P3).

## 44. Every imported source updates itself

**Release:** later

> **Spawned-by:** root

> **User impact:** today an SDK or Brand release reaches the OS only when a person runs the import, checks it and pushes it, so the OS falls behind its sources unseen (operator, 2026-12-12, `todo/answers.md` Q144 and Q145).

**Requested-by:** the operator, 2026-12-12 (Q144, Q145) and 2026-12-22: imports "in full (source code also)", with drift "managed through implemented mechanisms"

Every source in `todo/imports.json` is covered, not only the SDK (Q145): the art comes in through the `art` import kind, which the [graphics asset foundation](../08-graphics-ui/TODO-01-graphics-asset-foundation.md) sections 11 to 15 and 23 build, from five sources with a pin each: Impossible Icons, Cursors, Wallpapers, Sounds and Brand (operator, 2026-12-23).

- [ ] A new release tag of any imported source, or its Heliograph release message (`impossible/apps` for the SDK, each art source's own lane, or new assets on its main), starts an import of that tag in a throwaway worktree
- [ ] The import runs the full build, the boot matrix and the source's own checks (the SDK tests, the art checks of §12 and §14 there); all green lands it on main under the push lock, with no person
- [ ] A red import files a section naming what broke, and the pin stays where it was
  - The owning project gets one Heliograph request with the first failing test; the same commit is never tried or reported twice
- [ ] A source with no release is not forgotten: `python3 scripts/imports.py --behind` prints each pin, the newest commit with green CI, and the days and releases between, and exits 1 past 7 days or one release
  - A source that cannot be read is unknown, never in step. The run calls it between sections; a daily GitHub workflow only reports, so nothing races the run
- [ ] `python3 scripts/imports.py --update <source>` is the one import command behind both triggers: it runs `--alone` (`11-apps/TODO-15` §24) first and refuses a copy changed by hand
- [ ] An update is reviewed as every import is: the commit names the source's own review receipts, and the reviewer here reads the seam and every change without one
- [ ] Each source's state is a row in the SDK's family map (`00-infrastructure/TODO-10` §34)
- [ ] Every import commit carries the ABI manifest diff between the old and the new pin
- [ ] The watcher digest shows one drift line per imported source: pinned versus latest release, commits and days behind, ABI change pending; for the five art sources, the new icons, cursors, wallpapers and sounds waiting
- [ ] Every `--propose` pull request is tracked until merged, with an alert after a few days open
- [ ] Heliograph handshake: the SDK announces a release, the OS answers with the pin it took
- [ ] Fixture tests in `scripts/tests/test_imports.py`: a source 8 days ahead is over the limit, and one with red CI offers its last green commit
  - A failing test keeps the old pin and sends one request, not two; a hand-edited copy is refused
- [ ] Commit: `"imports: every imported source updates itself, end to end"`

**Test checkpoint:** a fixture SDK tag and a fixture art release are each imported in a throwaway worktree, a green run lands it (with its ABI diff, or its asset list), a red run files a section and leaves the pin, and the watcher digest shows each source's drift line.

## 45. Lane 5's engine is one line of the map: Codex while it has quota, Gemini otherwise

> **Spawned-by:** section 40 (split)

> **User impact:** lane 5 clears the review debt with Codex today as a session beside the lane system (`scripts/codex-lane/codex-lane.sh 5`); its permanent role should run inside the lane system on whichever engine has quota, never both (operator, 2026-12-12, `todo/answers.md` Q143).

Section 40 made a Codex writer a lane-system lane (lane 14). Lane 5 keeps its map entry and role; this section makes its engine switchable without a second writer.

- [x] A lane may name a model per engine (`models = { agy = ..., codex = ... }`); the start validates the engine and model pair and records both, and a recovery keeps the recorded pair
- [x] Lane 5's claims: its pile (`scripts/lane5/pile.py`, the review debt) first, then the ready rows best suited to Codex that no other lane owns, through `claim-next`, `claim-section` and `assign` alike
- [x] `scripts/codex-lane/codex-lane.sh`, its brief and the `lane-5-codex` registry entry retire into `lane.sh start lane-5`
- [x] Regression: lane 5 starts on each engine in turn, keeps the recorded pair on recovery, and claims debt first, then a ready row
- [x] Commit: `"lanes: lane 5's engine is one line of the map"`

**Test checkpoint:** `test_lane_lifecycle.py`, `test_four_lanes.py` and `test_lane_registry.py` pass through `bosun run --`.

> **Test runner:** `python3 -m pytest -q scripts/tests/test_lane_registry.py scripts/overnight/tests/test_watcher_panes.py scripts/overnight/tests/test_lane_lifecycle.py scripts/overnight/tests/test_four_lanes.py scripts/overnight/tests/test_lane_bus_integrator.py` (426 passed)
> **Notes:**
> - Per-engine `models = { agy = ..., codex = ... }` added in `.conclave/lanes.toml` and `scripts/lanes.py`; engine+model pair validated on start and preserved on recovery; `scripts/watcher/panes.py` resolves the recorded engine of armed/recovered writers; `scripts/campaign-icon.py` and `scripts/lane-desktop.sh` support both `codex` and `agy` icons for lane 5 and clean up legacy Lane 5 Codex shortcuts.
> - Lane 5 claims review debt from `scripts/lane5/pile.py` (`--json --repo-root`, `todo_fence.section_blocks` first-occurrence semantics) before Codex-suited ready rows across `claim-next`, `claim-section`, and `assign`. All lane 5 TODO reads use one bounded descriptor-first immutable snapshot (`_load_lane5_snapshot` + `_SnapCorpus`) with SHA-256 manifest parity, O(n * depth) set-based path collapse and overlap checks, and unified `lanes.encode_record` sizing.
> - `scripts/codex-lane/codex-lane.sh`, `scripts/codex-lane/shortcut.sh`, `docs/infrastructure/lane-prompts/lane-5-codex.md`, and `lane-5-codex` in `.conclave/registry.toml` retired into `lane.sh start lane-5`.
> **Verified:** 2026-12-13 | commit `ef1e38be8` | all items checked | build N/A (scripts, config and docs only) | tests 426 passed on `ef1e38be8` (lane registry, watcher panes, lane lifecycle, four-lane, integrator)
> **Quality reviewed:** 2026-12-13 | Codex 23x returned (plan, 6 round, 16 redesign plan passes; review cap 20+3 reached; follow-up section 48 filed by `review_spawn.py`) | every review finding fixed and regression-tested through `ef1e38be8` | scope: N/A (lane tooling; no kernel, boot or product code)

## 46. A worker builds a row that touches an orchestrator-only file; main lands that file

> **Spawned-by:** section 40 (review)

> **User impact:** a focus row that edits `todo/imports.json`, the Brand contract or the imported-programs TODO can never be claimed by a worker lane, so lane 14 cannot take phase 5 (the SDK import) or several phase 4 Brand rows, and those rows wait for main (`todo/answers.md` Q147).

- [x] A worker's claim of such a row leases its non-protected paths, and the protected edits travel with the handoff as a request main applies when it integrates
- [x] The lane's pin admits the row only when this path exists, and a test proves the protected files are still written only by main
- [x] Phase 5 returns to lane 14's pin in `.conclave/lanes.toml`
- [x] Commit: `"lanes: a worker builds a row that touches an orchestrator-only file, and main lands that file"`

**Test checkpoint:** `test_four_lanes.py` and `test_lane_bus_integrator.py` pass through `bosun run --`, with a phase 5 row claimed by a pinned worker and its `todo/imports.json` change landed by main.

- [x] The actual phase 5 section never authorizes its required ledger edit
  - P2, plan pass at `0d71ef9c8`, `todo/11-apps/TODO-15-imported-programs.md:61-77`
  - Recommendation: Resolve protected dependencies from the authoritative Import metadata, or explicitly declare the ledger in the real section. Exercise the actual phase 5 section text in the admission and handoff test.
- [x] The SDK import cannot produce the proposed worker-only commit
  - P2, plan pass at `0d71ef9c8`, `scripts/imports.py:746-749`
  - Recommendation: Design a worker-safe import preparation operation that produces the protected request without modifying the ledger. Define how the combined candidate is validated and committed on main while preserving Check 42. Test a real SDK import through the normal commit gates.
- [x] Protected application can overwrite a concurrent main edit
  - P1, plan pass at `0d71ef9c8`, `scripts/lane_bus.py:3902-3985`
  - Recommendation: Apply requests against an isolated, immutable integration base and publish through a checked Git transition. Preserve dirty index and working-tree changes and serialize publication with existing main-side writers. Test a concurrent edit after validation and before publication.
- [x] An interrupted multi-file application cannot safely resume
  - P2, plan pass at `0d71ef9c8`, `scripts/lane_bus.py:4153-4171`
  - Recommendation: Validate every target before mutation and persist attempt-bound application intent. Make recovery recognize exactly the requested output, reject unrelated changes, and complete or roll back the whole request. Test interruption after each replacement and before receipt persistence.
- [x] Landing recovery can report success after the protected edit is reverted
  - P2, plan pass at `0d71ef9c8`, `scripts/overnight/integrate.py:1042-1055`
  - Recommendation: Retain protected commit identities and before/after entries in landing evidence. Include them in subsequent survival and rollback classification, with a regression covering a protected-only revert after a successful landing.
- [x] Lane 5 admission retains contradictory protected-path rules
  - P2, plan pass at `0d71ef9c8`, `scripts/lane_bus.py:2053-2068`
  - Recommendation: Use one snapshot-derived lease and protected-request calculation across debt priority, fallback selection, claim-next, claim-section and assign. Test protected TODOs with explicit paths and candidate hints while the pinned lane is offline, preserving snapshot parity and debt priority.

- [x] [plan-delivery] Protected publication does not serialize with main-side ledger writers
  - P2, completion pass at `2b3c09a00`, `scripts/lane_bus.py:5402-5433`
  - Recommendation: Acquire the same primary-checkout ledger transaction lock around final validation, publication and checkout reconciliation whenever the request includes the ledger. Add a regression that pauses a main-side writer after its ledger read and verifies both updates survive.
- [x] [plan-delivery] Recovery cannot reconcile an interrupted multi-file checkout
  - P2, completion pass at `2b3c09a00`, `scripts/lane_bus.py:5071-5093`
- [x] [plan-delivery] The file-needs operation still writes protected files from a worker checkout
  - P2, completion pass at `2b3c09a00`, `scripts/imports.py:1456-1457`
  - Recommendation: Refuse file_needs in configured worker checkouts before any mutation, while preserving the existing scheduled job's dedicated detached checkout. Test that a worker with an unanswered need leaves both the index and working files unchanged.
- [x] [plan-delivery] The end-to-end admission test substitutes a reduced phase 5 section
  - P3, completion pass at `2b3c09a00`, `scripts/overnight/tests/test_lane_bus_integrator.py:2338-2351`
  - Recommendation: Load the real imported-programs section 1 into the fixture, assert all three protected paths and the non-protected leases, and exercise the combined SDK and Brand requests through the production commit hooks and main landing.

- [x] [repair-adversarial] Partial recovery can discard concurrent protected edits
  - P1, reconciliation pass at `093f5c7af`, `scripts/lane_bus.py:5110-5154`
  - Recommendation: Replace the unconditional checkout with a conflict-preserving reconciliation that validates index entries including modes under the index transaction and preserves displaced working files until their identities are verified. Add a regression injecting an edit between validation and replacement.
- [x] [plan-delivery] Manual file-needs still bypasses the shared ledger transaction
  - P2, reconciliation pass at `093f5c7af`, `scripts/imports.py:940-951`
  - Recommendation: Make file_needs participate in the shared ledger transaction. Revalidate the ledger snapshot before publishing its staged changes and prevent rollback from replacing concurrent updates. Test a paused manual filing against protected publication.
- [x] [repair-integration] Worker identification errors authorize file-needs writes
  - P2, reconciliation pass at `093f5c7af`, `scripts/imports.py:908-924`
  - Recommendation: Distinguish positively identified non-worker checkouts from indeterminate authority. Refuse mutation on discovery or configuration errors while explicitly preserving the scheduled detached checkout. Cover malformed primary configuration and failed Git discovery with unchanged-index and unchanged-worktree assertions.
- [x] [plan-delivery] Phase 5 production-hook coverage still omits the combined Brand request
  - P3, reconciliation pass at `093f5c7af`, `scripts/overnight/tests/test_lane_bus_integrator.py:2522-2550`
  - Recommendation: Extend the real-section production-hook scenario with the Brand migration and pending contract request. Assert the required non-protected leases, both requests at handoff, and both resulting blobs on main.

- [x] [repair-adversarial] Partial recovery can overwrite concurrent staged edits (follow-up filed in §52 at review cap)
  - P1, reconciliation pass at `ee82b6b13`, `scripts/lane_bus.py:5163-5175`
  - Recommendation: Validate and advance all affected entries within one exclusive index transaction. Reject changed or unmerged entries and add a regression that stages an edit between observation and advancement.
- [x] [plan-delivery] File-needs computes missing needs before acquiring the ledger lock
  - P2, reconciliation pass at `ee82b6b13`, `scripts/imports.py:950-955`
  - Recommendation: Revalidate the discovery against the current ledger and roadmap under the transaction lock before appending anything. Test two concurrent filings of the same need.
- [x] [repair-integration] The new ledger deadline can prevent staging and rollback
  - P2, reconciliation pass at `ee82b6b13`, `scripts/imports.py:954-955`
  - Recommendation: Keep expensive graph and plan preparation outside the short publication transaction, revalidate before publication, and give rollback an independent bounded cleanup deadline. Test both successful and failed validation beyond 30 seconds.
- [x] [repair-integration] A missing primary lane map still authorizes worker writes
  - P2, reconciliation pass at `ee82b6b13`, `scripts/imports.py:921-924`
  - Recommendation: Refuse indeterminate linked-checkout authority when the primary map is missing. Preserve the scheduled detached checkout through positive identification, and test missing-map refusal with unchanged index and working files.
- [x] [plan-delivery] Combined Phase 5 production-hook coverage remains absent (P3; separate combined SDK+Brand tests pass)
  - P3, reconciliation pass at `ee82b6b13`, `scripts/overnight/tests/test_lane_bus_integrator.py:2522-2548`
  - Recommendation: Extend the real Phase 5 scenario with the Brand migration and contract request. Assert the non-protected leases, both handoff requests and both landed blobs.

- [x] [repair-adversarial] Partial recovery still overwrites concurrent staged edits (follow-up filed in §52 at review cap)
  - P1, reconciliation pass at `52f940c77`, `scripts/lane_bus.py:5163-5175`
  - Recommendation: Validate and advance all affected entries within one exclusive index transaction. Reject changed or unmerged entries and add a regression that stages an edit between observation and advancement.
- [x] [plan-delivery] ID-only deduplication can silently omit SDK functions
  - P2, reconciliation pass at `52f940c77`, `scripts/imports.py:968-972`
  - Recommendation: Recompute missing functions against the locked ledger and staged roadmap, then allocate IDs for the remaining functions. Test concurrent filings with overlapping SDK revisions.
- [x] [repair-integration] Missing primary files still authorize a configured worker
  - P2, reconciliation pass at `52f940c77`, `scripts/imports.py:926-929`
  - Recommendation: Determine lane management from authoritative tracked repository metadata and refuse indeterminate linked-checkout authority. Preserve the scheduled detached job through positive identification. Test a configured worker with both primary markers absent.

- [x] [repair-integration] Git metadata errors still authorize linked worker writes
  - P2, reconciliation pass at `f6066d4c4`, `scripts/imports.py:927-933`
  - Recommendation: Verify the primary commit and inspect both paths through a successful Git tree listing. Refuse linked-checkout mutation on inspection errors. Test an unresolved primary HEAD with both markers absent, preserving the scheduled detached checkout through positive identification.

- [x] [repair-integration] A historical primary checkout still authorizes configured workers
  - P2, reconciliation pass at `a2e07b7ac`, `scripts/imports.py:927-933`
  - Recommendation: Require positive identification of an authorized linked checkout before allowing mutation when primary lacks both markers. Preserve the scheduled detached job and test a configured worker against a primary checkout predating the lane map.

> **Test runner:** `bosun run -- python3 -m pytest -q scripts/overnight/tests/test_lane_bus_integrator.py scripts/overnight/tests/test_four_lanes.py scripts/tests/test_brand_contract.py scripts/tests/test_imports.py` (379 passed)
> **Notes:**
> - Shared protected-edit primitives (`HANDOFF_PROTECTED_PATHS`, `is_handoff_protected`, single-call `_git_dirs`, fail-closed `worker_protected_auth` with linked-worktree `gitdir` resolution, bounded `acquire_flock`, `O_NOFOLLOW|O_NONBLOCK` 1 MiB capped `read_protected_edits`, `update_protected_edits`, `restore_protected_edit`, `clear_protected_edits`) live in `scripts/lanes.py`.
> - `scripts/lane_bus.py` computes unified snapshot-derived `leased_paths` and `protected_paths` (including authoritative `**Import:**` and `brand_contract.py` metadata) across `claim-next`, `claim-section`, `assign`, and lane 5 admission; gates pin admission on `PROTECTED_HANDOFF_ENABLED`; stores immutable protected-edit payloads by SHA-256 in `<bus>/protected-blobs/` (keeping `handoffs.json` compact); routes protected handoffs to `main`; serializes `integrate-apply-protected` per handoff via `_protected_apply_lock` and primary `imports-ledger.lock`; runs candidate-index Check 42 (including TODO-only protected edits) and Brand contract gates in dedicated process groups with pre-`Popen` `SIGTERM` teardown; builds direct protected commits via isolated `GIT_INDEX_FILE` (`read-tree`/`hash-object`/`update-index`/`write-tree`/`commit-tree`) published atomically via `git update-ref` and reconciled with safe 2-way `git read-tree -m -u` + full rollback/reject coverage, batched `cat-file --batch` landing survival verification, and post-lock worker cleanup.
> - `scripts/imports.py` and `scripts/brand_contract.py` refuse unauthorized worker writes (including `--file-needs`), emit claim-bound protected-edit requests in authorized worker checkouts (with per-source locks, deadline-bounded `_ledger_tx_lock` merges, lock-alias refusal, bounded proposal journals cleaned up on both main and worker mode, and direct `ls-remote` recovery), and validate staged worker commits against pending requests in `imports.py --check` (through production `.githooks` + `scripts/lint.sh`) and `scripts/brand_contract_gate.sh --staged`.
> - Phase 5 returned to lane 14's pin in `.conclave/lanes.toml`, and `docs/infrastructure/parallel-lanes.md` documents the protected-edit handoff contract. Review-cap follow-ups filed in §52 by `scripts/review_spawn.py --cap`.
> **Verified:** 2026-12-13 | commit `db698c29f` | all items checked | build N/A (scripts, config and docs only) | tests 379 passed on `ee82b6b13` (`test_lane_bus_integrator.py`, `test_four_lanes.py`, `test_brand_contract.py`, `test_imports.py`)
> **Quality reviewed:** 2026-12-13 | Codex 23x returned on canonical path (plan, round, performance -> optimization clean on `2b3c09a00`, completion, reconciliation; review cap 20+3 reached; follow-up §52 filed by `review_spawn.py --cap`) | scope: N/A (lane tooling; no kernel, boot or product code)

## 47. Every Codex Session Is Held Like the Others: a Stop Hook and a Heartbeat

> **Spawned-by:** root

On 2026-12-13 three Codex sessions stopped on their own and sat idle: Impossible Brand's runner ended a turn parked on a dependency, lane 14 ended when its standalone launcher no longer matched the lane system, and lane 5 set section work aside in stashes. The Claude runner has a Stop hook and a heartbeat (`scripts/overnight/heartbeat.sh`), and the agy lanes get both through `.agents/hooks.json` and `lanes.py`'s lane heartbeat, but a Codex session has neither: this repository has no `.codex/hooks.json`, and a Codex session started outside `lane.sh` has no heartbeat. The operator asked why on 2026-12-13.

- [x] `.codex/hooks.json` gives every Codex session in this repository the Stop hook the other engines have
  - It runs `scripts/agy-hook-bridge.py codex-stop`: Codex sends Claude's payload (`session_id`, `transcript_path`, `cwd`) and is held with `{"decision": "block"}`
  - The same guards decide as for an agy lane (`overnight_guard.py stop`, `run_phase_guard.py stop`) through one function, inside one budget; `stop_audit.py` reads Claude transcripts, so Codex's hook skips it
- [x] The shared stop decision holds an unattended writer by the work it still holds, since the run's guards hold only the armed run
  - A lane writer (`IMPOSSIBLE_OS_LANE`, not main) is held while it holds a claimed or assigned section, never while a stop of its lane is pending or recorded
  - A standalone Codex writer (`IMPOSSIBLE_OS_CODEX_WRITER`, set by its launcher) is held while its checkout has uncommitted work or commits origin lacks
  - An operator's session carries neither and is never held, a reviewer `codex-dispatch.sh` marks is never held, and damaged or unreadable state holds nothing
- [x] Codex approves the hook once per checkout through its own client: the first session in a checkout asks the person at the keyboard to trust the project hook, and Codex keeps the answer
  - The watcher answers that prompt in the lane's pane at each restart it makes; a helper script that approved through `codex app-server` was tried and removed after four review rounds kept finding process-lifecycle faults in it
  - A heartbeat restart reuses an approved checkout and is never asked; a new checkout or a changed `.codex/hooks.json` is asked again, so each is approved when it lands, and the watcher's park alert matches a writer left at the prompt
- [x] Every mapped Codex lane gets `lanes.py`'s heartbeat, which restarts a dead writer and nudges an idle one (`_codex_idle_secs`, already in place)
  - Lane 14 is mapped (section 40); lane 5's standalone Codex session has the Stop hook's writer hold but no heartbeat until section 45 maps it (-> XREF section 45) (-> XREF section 45, item "lane 5's engine is one line of the map")
- [x] A Codex session's goal survives a restart: a Codex lane always starts fresh from `docs/infrastructure/lane-prompts/worker.md`, which opens with the operating mandate, so the goal is that prompt; verify and keep it
- [x] Tests that fail first: the bridge holds a Codex stop exactly when it holds an agy stop and allows it otherwise; a malformed payload is held; the writer hold for lanes and standalone writers, reviewers, damaged bus state and pending stops
- [x] Commit: `"lanes: every Codex session has the Stop hook and heartbeat the other engines have"`

- [x] Nested Astra reviewers inherit the writer's Stop hold
  - P2, plan pass at `8af7f7d75`, `todo/00-infrastructure/TODO-11-lanes-and-integration.md:2453-2455`
  - Recommendation: Explicitly distinguish reviewer processes from writers at dispatch, including standalone writers, and test a nested review while the parent holds a claim.
- [x] Completed handoffs remain subject to the writer hold
  - P2, plan pass at `8af7f7d75`, `todo/00-infrastructure/TODO-11-lanes-and-integration.md:2454`
  - Recommendation: Use the bus claim state to distinguish actionable worker work from queued handoffs. Test ready handoffs with the orchestrator offline, subsequent rejection and resumed work.
- [x] An armed overnight guard can still trap an operator session
  - P2, plan pass at `8af7f7d75`, `todo/00-infrastructure/TODO-11-lanes-and-integration.md:2452-2456`
  - Recommendation: Resolve whether the session belongs to the unattended run before applying blocking guards. Preserve audit handling and test an unmarked operator alongside an armed run in the same checkout.

- [x] [plan-delivery] Rejected handoffs escape the writer hold
  - P2, completion pass at `88b2402d4`, `scripts/lanes.py:561-562`
  - Recommendation: Include fix-requested in the actionable states and test the complete claimed, ready, rejected, repaired and resubmitted lifecycle.
- [x] [plan-delivery] Alternate reviewer routes retain the writer's Stop hold
  - P2, completion pass at `88b2402d4`, `scripts/codex-dispatch-with-files.sh:44-49`
  - Recommendation: Apply the reviewer environment consistently to both alternate wrappers, clearing both writer markers and setting IMPOSSIBLE_OS_REVIEWER=1. Exercise each route with a stub companion under inherited writer and run markers.
- [x] [record] The completed heartbeat item still has a standalone exception
  - P3, completion pass at `88b2402d4`, `todo/00-infrastructure/TODO-11-lanes-and-integration.md:2460-2461`
  - Recommendation: Narrow the completed item to mapped Codex lanes and explicitly record standalone heartbeat recovery as outstanding under section 45.

> **Test runner:** `bosun run -- python3 -m pytest -q scripts/overnight/tests/test_four_lanes.py scripts/overnight/tests/test_lane_lifecycle.py scripts/overnight/tests/test_dispatch_recognition.py scripts/overnight/tests/test_agy_hook_bridge.py scripts/overnight/tests/test_dispatch_reviewer_env.py scripts/overnight/tests/test_broker_flag_guard.py scripts/watcher/tests/test_record.py` (284 passed)

> **Notes:**
> - `.codex/hooks.json` runs `scripts/agy-hook-bridge.py codex-stop`; agy and Codex share one stop decision (`_stop_reason`), inside one 45 s budget.
> - A lane writer is held while it has a claimed, assigned or fix-requested section on its own repository's bus; a standalone Codex writer (`IMPOSSIBLE_OS_CODEX_WRITER`) while its checkout is dirty or ahead of origin; a reviewer (`CODEX_REVIEWER_DISPATCH=1` or `IMPOSSIBLE_OS_REVIEWER=1`) and an operator session never.
> - Codex reads trust and `.codex/` for linked worktrees from the primary repository checkout (`~/impossible/OS`), not the worktree (verified 2026-12-13 on a scratch repo: worktree `.codex/hooks.json` never fires, whereas `main/.codex/hooks.json` fires with `cwd` set to the worktree). Therefore trust is approved once per repository (keyed on `/home/derickpayne/impossible/OS`), section 47's Stop hook reaches Codex lanes only once the primary checkout holds `.codex/hooks.json`, and an already-running Codex lane needs a restart after the primary first receives the file. The watcher's park alert matches the trust prompt and the watch-lanes skill says to trust only the bridge command. An automatic approval helper was built and removed after five rounds of findings in its own code.
> - Not exercised end to end: the full rejected-and-resubmitted handoff lifecycle and the two alternate review wrappers under a stub companion; covered by the claim-state and env-marker tests only.
> **Verified:** 2026-12-13 | commit `3f3a253b1` | all items checked | build N/A (scripts, hooks and TODO only) | tests 284 passed on `3f3a253b1` (bosun: four-lane, lifecycle, dispatch recognition, bridge, reviewer env, broker flag guard, watcher record)
> **Quality reviewed:** 2026-12-13 | Codex 20x returned (2 plan, 11 round, 4 performance, 1 completion, 2 reconciliation), plus one round that did not run (rc 127; the reviewer env bug it exposed was fixed with a test) and one stopped because it started on uncommitted code | every finding fixed; the round and the performance pass on `3f3a253b1`, clean tree, both clean; the reconciliation clean on `1bbc8fb9f` and again on `3f3a253b1` | scope: N/A (lane tooling; no kernel, boot or product code)
## 48. Review follow-up: Lane 5's engine is one line of the map: Codex while it has quota, Gemini otherwise

> **Spawned-by:** section 45 (review)

> **User impact:** Claim-next still takes the last duplicate heading's title, and the other findings below, stay in the shipped code until this section lands.

Section 45 (Lane 5's engine is one line of the map: Codex while it has quota, Gemini otherwise) reached its review cap with these findings open. Filed by `scripts/review_spawn.py`; fix them as one change, not case by case.

- [/] Claim-next still takes the last duplicate heading's title
  - P2, round pass at `83af92dac`, `scripts/lane_bus.py:1043-1051`
  - Recommendation: Retain the first section block's title alongside its text in the bus index and use it for on-disk candidates. Assert that claim-next returns and persists First debt in the duplicate-heading regression.
- [/] Run the owed performance pass for section 45 (blocked past the review cap)
- [/] Run the owed completion pass for section 45 (blocked past the review cap)

> **Deferred:** Removed with the lane system (operator 2026-12-16, Q160): main builds everything and the code these items name is gone; revivable from git history -> XREF: 00-infrastructure/TODO-11-lanes-and-integration.md §61 (item: "The lane code goes: `lanes.py`, `lane_bus.py`, `lane.sh`, `lane-desktop.sh`, `lane_registry.py`, `lane5/`, `mechanics/`, the lane map and registry, their hooks, tests, prompts and docs")

## 49. Codex lanes exclude networking and security rows and hand off filter refusals

> **Spawned-by:** root

> **User impact:** OpenAI's cybersecurity filter refused a Codex lane 5 turn mid-section on 2026-12-13 (network interface manager: DHCP reply validation, ARP update races); work was kept on local branch `lane5/netif-handoff` (`f9e5b650e`) in `../impossible-os-lane-5-codex`. Section 45 retired `lane-5-codex.md`, so the brief can no longer carry the rule, and Codex lanes can still claim networking or security rows only to stall mid-section.

- [/] `.conclave/lanes.toml` and `scripts/lanes.py` carry an engine-aware row exclusion rule so any `codex`-engine lane excludes network-stack and security rows (domain `07-networking`, firewall, crypto, auth)
- [/] `scripts/lane_bus.py` enforces the engine exclusion across `claim-next`, `claim-section`, `assign`, `_pin_match`, and lane 5's debt/ready selection from the primary checkout
- [/] `worker.md` and `lane_bus.py` define filter-refusal handoff: commit partial work to a handoff branch, release naming branch and SHA, and take the next row
- [/] `D07 T01 §5` (Network Interface Manager) and local branch `lane5/netif-handoff` (`f9e5b650e`) in `../impossible-os-lane-5-codex` are handed to a non-Codex writer
- [/] Regression: Codex skips `07-networking`, firewall, crypto, and auth rows across claim routes while non-Codex lanes claim them; filter-refusal release records the handoff branch
- [/] Commit: `"lanes: exclude networking and security rows from Codex lanes and hand off filter refusals"`

**Test checkpoint:** `test_four_lanes.py` and `test_lane_bus_integrator.py` pass through `bosun run --`.

> **Deferred:** Removed with the lane system (operator 2026-12-16, Q160): main builds everything and the code these items name is gone; revivable from git history -> XREF: 00-infrastructure/TODO-11-lanes-and-integration.md §61 (item: "The lane code goes: `lanes.py`, `lane_bus.py`, `lane.sh`, `lane-desktop.sh`, `lane_registry.py`, `lane5/`, `mechanics/`, the lane map and registry, their hooks, tests, prompts and docs")

## 50. A clean tools checkout kept at origin/main for lane machinery

> **Spawned-by:** root

> **User impact:** lane machinery currently runs from the runner's primary checkout `~/impossible/OS`, which only fast-forwards when the runner pushes a section (2026-12-13: 94 commits behind for 11 hours during one FAT32 section). As a result `lane.sh`, the lane registry, watcher scripts (`steer`, `panes`, `record`), and launchers lag `origin/main`; lane 14 could not join the lane system, the SDK Codex entry did not resolve, and section 47 did not reach Codex lanes. The scripted integrator does not fix this.

- [/] Maintain a dedicated never-edited tools worktree (kept fast-forwarded to `origin/main` on every fetch) as the script and config root for lane machinery
- [/] `scripts/lane.sh`, `scripts/watcher/` (`steer`, `panes`, `record`), `scripts/lane_registry.py`, and lane launchers resolve the tools checkout as their root instead of the runner's `~/impossible/OS` checkout
- [/] Note the Codex limit: `.codex/hooks.json` and project trust still load from `~/impossible/OS`, so hook updates reach Codex lanes only once primary advances and the lane restarts
- [/] Regression: when the runner's primary checkout lags `origin/main` by one or more commits, `lane.sh`, `lane_registry.py`, and watcher `panes`/`record`/`steer` still resolve current map entries and scripts from the tools checkout
- [/] Commit: `"lanes: resolve lane machinery from a clean tools checkout kept at origin/main"`

**Test checkpoint:** `test_lane_registry.py`, `test_watcher_panes.py`, and `test_lane_lifecycle.py` pass through `bosun run --`.

> **Deferred:** Removed with the lane system (operator 2026-12-16, Q160): main builds everything and the code these items name is gone; revivable from git history -> XREF: 00-infrastructure/TODO-11-lanes-and-integration.md §61 (item: "The lane code goes: `lanes.py`, `lane_bus.py`, `lane.sh`, `lane-desktop.sh`, `lane_registry.py`, `lane5/`, `mechanics/`, the lane map and registry, their hooks, tests, prompts and docs")

## 51. Manual lanes 17 (Claude), 18 (Codex), and 19 (Gemini) for hands-on operator work

**Release:** later

> **Spawned-by:** root

> **User impact:** an unregistered Codex terminal in `../impossible-os-codex` caused lane 5 to assume another lane 5 was active (2026-12-13, 08:04 to 08:36 idle). Dedicated manual lanes 17 (Claude), 18 (Codex), and 19 (Gemini) give the operator's hands-on work (weekend plan worker hosts and moving lanes to their homes) registered worktrees, badges, and row announcements without watcher interference.

- [x] Add registry kind `"manual"` in `.conclave/registry.toml` and `scripts/lane_registry.py` for lanes 17 (Claude), 18 (Codex), and 19 (Gemini) with fixed engine per number and worktree `../impossible-os-lane-<N>`
- [x] Raise the lane number cap from 1..16 to 1..19 across `scripts/lane_registry.py`, `scripts/watcher/panes.py` (`identify`), `scripts/watcher/record.py`, `scripts/watcher/check.sh`, and status rows
- [x] Watcher reads and reports manual lanes 17 to 19 in status and digests, but never steers, never idle-alerts, and never nudges them
- [x] Generate desktop shortcuts with the square badge overlay for manual lanes 17, 18, and 19 via `scripts/lane-desktop.sh` and `scripts/campaign-icon.py`
- [x] Manual lanes push only under `scripts/overnight/integrate.py push-lock` and announce any row they take (bus claim or Heliograph) so lanes 1 to 16 skip it
- [x] Regression: registry, `panes.identify`, `record`, and `check.sh` resolve lanes 17 to 19 as `manual`, watcher refuses steer/nudge/idle-alert on them, and shortcuts/icons build for 17 to 19
- [x] Commit: `"lanes: register manual lanes 17 to 19 for hands-on operator work"`

**Test checkpoint:** `test_lane_registry.py`, `test_watcher_panes.py`, and `test_lane_lifecycle.py` pass through `bosun run --`.

- [x] Manual sessions cannot pass the existing launcher admission checks
  - P2, plan pass at `cc9b7dc3b`, `scripts/lanes.py:4550-4558`
  - Recommendation: Add registry-backed admission specifically for manual session-start and accept manual entries in its lookup. Keep manual lanes outside ordinary worker lifecycle commands. Test actual CLI launch and reattachment for all three engines.
- [x] A manual claim can prevent its own writer from committing
  - P2, plan pass at `cc9b7dc3b`, `scripts/lanes.py:1315-1323`
  - Recommendation: Define manual checkout identity and lease ownership explicitly in the staged gate, or introduce a row-only announcement with deliberately empty path leases. Test a real claim, staged commit and release while another lane still respects the reservation.
- [x] Direct manual pushes have no enforceable push-lock contract
  - P2, plan pass at `cc9b7dc3b`, `.githooks/pre-push:49-74`
  - Recommendation: Recognize verified manual worktrees separately from workers and require evidence that the push is running under the shared integrate.py push-lock. Test unlocked refusal, locked success and contention with an integrator push.
- [x] Abandoned manual claims survive automatic stale-claim recovery
  - P2, plan pass at `cc9b7dc3b`, `scripts/lane_bus.py:1672-1691`
  - Recommendation: Define a manual claim lifetime and recovery mechanism backed by verified session identity or a renewable lease. Preserve claims during uncertain liveness and provide explicit recovery for abandoned sessions. Test crash, restart, stale release and concurrent reclamation.

- [x] [plan-delivery] A stale manual release deletes newer reservations
  - P2, completion pass at `572f43f29`, `scripts/lane_bus.py:8906-8917`
  - Recommendation: Require the expected claim ID for ordinary manual release and compare it under the bus lock. Provide a separate explicit recovery operation for abandoned claims. Test a delayed release after reaping and reclamation.
- [x] [plan-delivery] Integration can strand pending ecosystem requests
  - P2, completion pass at `572f43f29`, `scripts/lane_bus.py:5088-5095`
  - Recommendation: Replay and persist pending ecosystem publication before allowing integration to begin, or refuse the transition until publication succeeds. Exercise both new and deduplicated requests with an interrupted publication followed immediately by integration.
- [x] [plan-delivery] Launcher admission and reattachment are tested for only one placeholder process
  - P3, completion pass at `572f43f29`, `scripts/overnight/tests/test_manual_lanes.py:201-248`
  - Recommendation: Parameterize a CLI-level desktop launcher test across lanes 17, 18 and 19 using isolated tmux sockets and instrumented engine executables. Verify the worktree, engine, environment, recorded pane and second-launch attachment.
- [x] [record] The follow-up describes a failure ordering the candidate already changed
  - P3, completion pass at `572f43f29`, `todo/00-infrastructure/TODO-11-lanes-and-integration.md:2754-2760`
  - Recommendation: Reconcile section 53 against the candidate, record the implemented ordering change, and retain the outstanding publication recovery and regression requirements with current code references.

- [x] Integration accepts incomplete deduplicated ecosystem recovery
  - P2, reconciliation pass at `165aa36c2`, `scripts/lane_bus.py:5088-5093`
  - Recommendation: Persist enough information to reconstruct deduplicated requests, or refuse replay when their referenced request is missing. Validate publication before clearing pending intent in both integration and reaping.
- [x] The launcher regression bypasses desktop launch and attachment
  - P3, reconciliation pass at `165aa36c2`, `scripts/overnight/tests/test_manual_lanes.py:1022-1049`
  - Recommendation: Run the desktop launcher for each manual lane with bounded instrumented engines. Assert the observed executable, checkout, lane environment, recorded writer pane and second-launch attachment.
- [x] Ecosystem regression never exercises integrate-begin
  - P3, reconciliation pass at `165aa36c2`, `scripts/overnight/tests/test_manual_lanes.py:978-998`
  - Recommendation: Interrupt publication after durable handoff and claim writes, invoke integrate-begin immediately without reaping, and verify durable publication and retry idempotency for both new and deduplicated requests.

- [x] Previously persisted deduplicated requests still disappear during recovery
  - P2, reconciliation pass at `46f0defaf`, `scripts/lane_bus.py:4739-4747`
  - Recommendation: Validate pending requests before appending them when no matching ecosystem entry exists. Refuse incomplete reconstruction and preserve pending intent in both integration and reaping. Add a legacy-record recovery regression.
- [x] Replay regression supplies the repaired payload itself and omits retry
  - P3, reconciliation pass at `46f0defaf`, `scripts/overnight/tests/test_manual_lanes.py:978-1008`
  - Recommendation: Exercise the actual handoff producer with one existing deduplicated request and one new request. Interrupt ecosystem publication after handoff and claim persistence, empty the ecosystem store, then invoke integrate-begin and simulate a retry before pending intent is cleared. Assert complete payloads and exactly one durable request per dedupe key.

- [x] Rejected replay can still publish partial ecosystem changes
  - P2, reconciliation pass at `d2ab2ea34`, `scripts/lane_bus.py:2039-2047`
  - Recommendation: Validate the entire pending batch against a staged dedupe map before mutating shared requests, or apply each handoff to an isolated copy and commit it only on success. Add a mixed-batch regression with another successful handoff.
- [x] Empty summary rejects a handoff after its ready state is durable
  - P2, reconciliation pass at `d2ab2ea34`, `scripts/lane_bus.py:4747-4751`
  - Recommendation: Validate the fully constructed ecosystem requests before writing handoffs or claims. Exercise an empty inherited summary and assert that rejection leaves both durable records unchanged.
- [x] Legacy reaper regression bypasses the recovery branch
  - P3, reconciliation pass at `d2ab2ea34`, `scripts/overnight/tests/test_manual_lanes.py:1009-1032`
  - Recommendation: Pass the matching ready claim into the reaper and assert that the handoff remains ready, publication was attempted, and durable intent survives. Exercise the real handoff producer with new and deduplicated requests, interrupt publication, then retry through integrate-begin and verify durable uniqueness.

- [x] Replay regression still passes against the broken implementation (P3 producer end-to-end test tracked in §53)
  - P3, reconciliation pass at `88a38ad02`, `scripts/overnight/tests/test_manual_lanes.py:978-1047`
  - Recommendation: Use a nonempty summary for the first mixed-batch request, verify replay reached the invalid second request, and test empty-summary success separately. Exercise the real handoff producer with existing and new requests, interrupt publication, then retry through integrate-begin and verify durable uniqueness.

Verified: 2026-12-13, `test_lane_registry.py` + `test_record.py` + `test_manual_lanes.py` + `test_campaign_icon.py` (60 passed, 30 subtests) and `test_lane_lifecycle.py` (120 passed via `bosun run --`).
Quality reviewed: 2026-12-13, Astra four-pass chain (`plan`, `round`, `performance`, `completion`, `reconciliation`, HIGHEST: P3, follow-up producer regression tracked in §53).

---

## 52. Review follow-up: A worker builds a row that touches an orchestrator-only file; main lands that file

**Release:** later

> **Spawned-by:** section 46 (review)

> **User impact:** a hand-run SDK-needs filing holds the import ledger through a plan rebuild, and a failed one can erase edits made meanwhile.

Section 46 (A worker builds a row that touches an orchestrator-only file; main lands that file) reached its review cap with these findings open. Filed by `scripts/review_spawn.py`; fix them as one change, not case by case.

- [/] A switch after pre_head still reverses main (ended with the lane system, section 61: the code it names is gone)
  - P2, round pass at `9ab21db20`, `scripts/lane_bus.py:5041-5073`
  - Recommendation: Protect checkout reconciliation against concurrent checkout transitions or safely reconcile the verified unintended reversal before returning. Inject the switch immediately before executing the reverse read-tree and assert that main retains its new protected files with a clean index and working tree.
- [/] Exact-tip recovery leaves a concurrent revert staged for reversal (ended with the lane system, section 61: the code it names is gone)
  - P2, round pass at `9ab21db20`, `scripts/lane_bus.py:5230-5232`
  - Recommendation: Bind reconciliation to the validated main tip and safely restore any changes attributable to reconciliation when that tip moves, preserving independent edits. Extend the exact-tip regression to assert that the reverted content and clean index survive the refusal before performing cleanup.
- [/] [repair-adversarial] Partial recovery still overwrites concurrent staged edits (ended with the lane system, section 61: the code it names is gone)
  - P1, reconciliation pass at `db698c29f`, `scripts/lane_bus.py:5163-5175`
  - Recommendation: Validate and advance all affected entries within one exclusive index transaction. Reject changed or unmerged entries and add a regression that stages an edit between observation and advancement.
- [x] [repair-integration] The new HEAD check can reject the scheduled detached filing job: fixed with section 61, `imports.py` has no worker check left
  - P2, reconciliation pass at `db698c29f`, `scripts/imports.py:928-937`
  - Recommendation: Positively identify the detached checkout using the scheduled job's existing ownership record and verified Git worktree identity. Preserve worker refusal and test both checkout types against a historical primary.
- [/] Partial recovery still overwrites concurrent staged edits (ended with the lane system, section 61: the code it names is gone)
  - P1, performance pass at `db698c29f`, `scripts/lane_bus.py:5163-5175`
  - Recommendation: Validate and advance all affected entries in one exclusive index transaction. Reject changed or unmerged entries and test a concurrent stage between observation and advancement.
- [ ] Manual filing holds the ledger lock across graph and plan rebuilds
  - P2, performance pass at `db698c29f`, `scripts/imports.py:964-968`
  - Recommendation: Prepare the graph and plan against an isolated snapshot outside the ledger lock. Revalidate the ledger and relevant staged inputs under a short publication lock, retry preparation on drift, and bound rollback independently. Exercise a delayed graph build alongside protected publication.
- [ ] [plan-delivery] Manual filing rollback can erase concurrent working edits
  - P1, reconciliation pass at `db698c29f`, `scripts/imports.py:1023-1035`
  - Recommendation: Prepare and validate generated changes in isolation. Publish against verified snapshots and preserve any displaced file whose contents have changed. Add a regression that edits a touched file during failed validation.
- [x] [repair-integration] The scheduled detached filing job can still be refused: fixed with section 61, `imports.py` has no worker check left
  - P2, reconciliation pass at `db698c29f`, `scripts/imports.py:928-937`
  - Recommendation: Identify the scheduled detached checkout through its existing ownership record and verified Git worktree identity. Test both scheduled and configured worker checkouts against a historical primary.
- [/] [repair-adversarial] Partial recovery can overwrite concurrent staged edits (ended with the lane system, section 61: the code it names is gone)
  - P1, reconciliation pass at `db698c29f`, `scripts/lane_bus.py:5163-5175`
  - Recommendation: Validate and advance all affected entries within one exclusive index transaction. Reject changed or unmerged entries and test concurrent staging between observation and advancement.

---
## 53. Review follow-up: Manual lanes 17 (Claude), 18 (Codex), and 19 (Gemini) for hands-on operator work

> **Spawned-by:** section 51 (review)

> **User impact:** Ordering (`5d3137d01`) and `cmd_integrate_begin` replay of `pending_ecosystem` landed in section 51; only the end-to-end interrupted-publication -> `cmd_integrate_begin` regression remains tracked here.

Section 51 (Manual lanes 17 (Claude), 18 (Codex), and 19 (Gemini) for hands-on operator work) stopped its review chain (the spiral detector) with these findings open. Filed by `scripts/review_spawn.py`; reconciled against `5d3137d01` and section 51's completion repair.

- [/] Add an end-to-end interrupted-publication to `cmd_integrate_begin` regression for new and deduplicated ecosystem requests in `scripts/lane_bus.py` (ordering and replay landed in section 51)

> **Deferred:** Removed with the lane system (operator 2026-12-16, Q160): main builds everything and the code these items name is gone; revivable from git history -> XREF: 00-infrastructure/TODO-11-lanes-and-integration.md §61 (item: "The lane code goes: `lanes.py`, `lane_bus.py`, `lane.sh`, `lane-desktop.sh`, `lane_registry.py`, `lane5/`, `mechanics/`, the lane map and registry, their hooks, tests, prompts and docs")

---

## 54. Review follow-up: The runner hands integration to the integrator

> **Spawned-by:** section 21 (review)

> **User impact:** Rollback footer regex breaks focus-plan admission, and the other findings below, stay in the shipped code until this section lands.

Section 21 (The runner hands integration to the integrator) stopped its review chain (the spiral detector) with these findings open. Filed by `scripts/review_spawn.py`; fix them as one change, not case by case.

- [/] Rollback footer regex breaks focus-plan admission
  - P1, round pass at `4bdd9b1e2`, `scripts/lane_bus.py:8425`
  - Recommendation: Reuse the existing strict footer regex or give the proof regex a distinct name. Add a regression that loads the complete module and reads the certified focus plan through _focus_rows.
- [/] Concurrent track regeneration conflicts before normalization runs
  - P2, round pass at `4bdd9b1e2`, `scripts/overnight/integrate.py:3237-3246`
  - Recommendation: Construct and verify the track inverse using the same authored-content representation before applying the reverse, then regenerate synchronized cells and the footer. Exercise a real certified track changed by both the batch and a later runner commit.
- [/] Rollback proof disagrees with the planner's row grammar
  - P2, round pass at `4bdd9b1e2`, `scripts/lane_bus.py:8422-8437`
  - Recommendation: Use the existing planner ROW_RE through _load_todo_plan(), normalize only its recognized generated cells, and preserve unrecognized lines exactly. Test alphanumeric references, trailing whitespace and extra cells.
- [/] Track comparison discards file modes and authored byte differences
  - P2, round pass at `4bdd9b1e2`, `scripts/lane_bus.py:8476-8499`
  - Recommendation: Compare track entry modes and types before normalizing blob contents. Preserve authored line delimiters and final-newline presence, and retain the pinned track mode when constructing the rollback index.

- [/] [repair-adversarial] A non-UTF-8 staged filename crashes stamp rejection
  - P1, reconciliation pass at `8548f315a`, `scripts/overnight/integrate.py:2084-2088`
  - Recommendation: Use lossless filesystem decoding for both path enumerations and escape undecodable bytes in diagnostic text before writing artifacts. Add a regression covering an invalid-byte staged path and verify that rejection settles normally.
- [/] [record] The carriage-return regression still bypasses stamp validation
  - P3, reconciliation pass at `8548f315a`, `scripts/overnight/tests/test_integrate_live.py:2231-2236`
  - Recommendation: Stage a modification to the tracked carriage-return filename and assert that _stamp_bound accepts it while rejecting an unrelated staged path.

> **Deferred:** Removed with the lane system (operator 2026-12-16, Q160): main builds everything and the code these items name is gone; revivable from git history -> XREF: 00-infrastructure/TODO-11-lanes-and-integration.md §61 (item: "The lane code goes: `lanes.py`, `lane_bus.py`, `lane.sh`, `lane-desktop.sh`, `lane_registry.py`, `lane5/`, `mechanics/`, the lane map and registry, their hooks, tests, prompts and docs")

---

## 55. A waiting worker blocks on the bus instead of polling with model turns

> **Spawned-by:** root

> **User impact:** a worker whose handoff waits for main re-ran `lane_bus.py poll` from a model timer every 2 to 3 minutes (lane 14, 2026-12-14 00:31: "Handoff 3288a62817 is still awaiting Orchestrator integration on main. Scheduled a 180s wakeup"). Each wakeup is a whole model turn that reloads the lane's context to run one command, so every waiting lane spends 20 to 30 turns an hour on nothing, for as long as main's section runs (the FAT32 section ran a day).

The worker brief says to "wait cleanly and re-poll later" (`docs/infrastructure/lane-prompts/worker.md`, step 2), and `lane_bus.py poll` returns at once, so the only way an agent can wait is a model-driven timer.

- [/] `lane_bus.py wait <lane> [--timeout S]` blocks in one command until something changes for the lane, then exits 0; 124 on timeout
  - Something changes: an unread message (`landed`, `fix_request`, `steer`, `assign` and the rest), or `claim-next` no longer answering `waiting-for-orchestrator`
  - It prints what changed and sleeps between checks with no model involved
  - The default timeout stays under every engine's command limit (agy, Claude Code, Codex), so one call waits as long as one tool call may run
- [/] The worker brief replaces "wait cleanly and re-poll later" with: run `wait`, and on 124 run it again; no timers while a handoff or assignment is pending
- [/] Regression: a waiting lane wakes within one check interval of `landed` and of `fix_request`, returns 124 on timeout, and starts no model turn while it waits
- [/] Commit: `"lanes: a waiting worker blocks on the bus instead of polling with model turns"`

**Test checkpoint:** `test_four_lanes.py` and `test_lane_lifecycle.py` pass through `bosun run --`; a live lane with a pending handoff shows one `wait` call per timeout period and no timer turns.

> **Deferred:** Removed with the lane system (operator 2026-12-16, Q160): main builds everything and the code these items name is gone; revivable from git history -> XREF: 00-infrastructure/TODO-11-lanes-and-integration.md §61 (item: "The lane code goes: `lanes.py`, `lane_bus.py`, `lane.sh`, `lane-desktop.sh`, `lane_registry.py`, `lane5/`, `mechanics/`, the lane map and registry, their hooks, tests, prompts and docs")

---

## 56. Plan tracks are hand-written: a merge or a commit never loses their rows

**Release:** later

> **Spawned-by:** root

> **User impact:** operator-pinned focus-plan rows vanished twice. A plan regeneration after a rebase (b5d241e5e, 2026-12-12) took the older `todo/focus-plan.md` and dropped the Brand import rows the operator had pinned that day (Q145), and a section commit (72764a8bd, 2026-12-11) dropped the scheduler's lost-wakeup row (D03 T06 section 15). Both were restored by hand on 2026-12-13 (9b578284d, 3cd814256).

The sync rewrites only each row's box, title, Needs and item count; which rows a track holds, their order and the prose around them are written by hand, by the operator or a session acting on the operator's decision. A merge that takes either side of a track therefore loses decisions. The lanes' patch identity and the scripted integrator's rollback made the same mistake; both went with the lane system (section 61).

- [ ] A conflicted track is merged row by row and then synced, never resolved by taking one side
  - The union of both sides' rows in the newer side's order, prose from the side that changed it; a row one side removed goes only when that side's commit says why
- [ ] `todo-plan.py --check` refuses a commit that drops an open section's row from a track unless the commit message names the row
- [ ] Regression: a rebase keeps both sides' rows, and a commit that drops an open row without naming it is refused
- [ ] Commit: `"todo-plan: plan tracks are hand-written; a merge or a commit never loses their rows"`

**Test checkpoint:** the todo-plan tests pass; the lost-row scan over the focus plan's history finds no open section dropped by a commit that does not name it.

---

## 57. Activate the integrator culprit judge replay (`anthropic/claude-opus-5-5` with the `integrator` key)

> **Spawned-by:** section 25 (review)
> **User impact:** The integrator's `culprit` judge stays in report-only mode (falling back to binary-search halving on red batches) until an authorized host with the `integrator` key records genuine passing replay evidence.

- [/] Record passing `culprit` replay evidence on an authorized host with the `integrator` key and enable live culprit selection in `.conclave/mechanics.json`
  - Run `python3 scripts/overnight/replay/mechanics/replay.py culprit --record --provider anthropic/claude-opus-5-5`, verify `mechanics.may_act('culprit')` returns `True`, and commit `scripts/overnight/replay/mechanics/culprit@anthropic-claude-opus-5-5.json` with `.conclave/mechanics.json`.

> **Deferred:** Removed with the lane system (operator 2026-12-16, Q160): main builds everything and the code these items name is gone; revivable from git history -> XREF: 00-infrastructure/TODO-11-lanes-and-integration.md §61 (item: "The lane code goes: `lanes.py`, `lane_bus.py`, `lane.sh`, `lane-desktop.sh`, `lane_registry.py`, `lane5/`, `mechanics/`, the lane map and registry, their hooks, tests, prompts and docs")

---

## 58. Review follow-up: Receipt binding and worker handoff: transcript, lock and manifest fixes

> **Spawned-by:** section 22 (review)

> **User impact:** [repair-adversarial] Spend reads remain independent of both manifest integrity checks, and the other findings below, stay in the shipped code until this section lands.

Section 22 (Receipt binding and worker handoff: transcript, lock and manifest fixes) reached its review cap with these findings open. Filed by `scripts/review_spawn.py`; fix them as one change, not case by case.

- [/] [repair-adversarial] Spend reads remain independent of both manifest integrity checks
  - P2, reconciliation pass at `70cdc9c56`, `scripts/lane_bus.py:4155-4161`
  - Recommendation: Calculate spend and section depth from the same immutable manifest snapshot used for receipt selection. Add a capped-handoff regression that temporarily substitutes a plan-only manifest specifically during spent_passes, restores the original before verification, and requires either a retry or plan-only handoff.
- [/] Receipt selection still accepts a stale clean chain
  - P2, round pass at `f0da741a7`, `scripts/lane_bus.py:4280-4283`
  - Recommendation: Select newest receipts from the same frozen history used for spend, preserving refusal and unreadable-line semantics. Add a regression that temporarily removes the newest blocking round during selection and requires refusal.
- [/] Section-start lookup can still change the effective pass cap
  - P2, round pass at `f0da741a7`, `scripts/lane_bus.py:4122-4127`
  - Recommendation: Derive the covering start from the validated snapshot plan using plan_start and retain the existing ancestry checks. Add a regression exercising the ordinary-to-deep cap transition during a transient section-start substitution.

- [/] Import bypasses the manifest line limit and can exhaust memory
  - P1, performance pass at `97e86aeef`, `scripts/lane_bus.py:7076-7080`
  - Recommendation: Share the bounded LF-delimited manifest reader across handoff and both import scans. Reject oversized records before materializing them and add import regressions for damaged worker and main manifests.
- [/] [repair-integration] Later chain refusals lose worker stop obligations
  - P2, reconciliation pass at `17daf7462`, `scripts/lane_bus.py:7254-7261`
  - Recommendation: Transfer stop obligations through a shared, revalidated publication path for every chain refusal that routes review to main. Add a regression covering an existing native main review and an unfiled worker stop.
- [/] [repair-adversarial] A stale import can publish stops after requeue
  - P2, reconciliation pass at `17daf7462`, `scripts/lane_bus.py:7254-7260`
  - Recommendation: Reacquire the bus and revalidate the live handoff, attempt and placement immediately before publishing refusal-path stops. Use nonblocking ledger acquisition and test a requeue between snapshot and section-lock acquisition.
- [/] [record] The final candidate lacks the required round and performance coverage
  - P2, reconciliation pass at `17daf7462`, `todo/00-infrastructure/TODO-11-lanes-and-integration.md:951-953`
  - Recommendation: Keep these obligations open. Record the outstanding candidate-specific reviews in section 58 under the cap procedure and obtain qualifying evidence before declaring them complete.

> **Deferred:** Removed with the lane system (operator 2026-12-16, Q160): main builds everything and the code these items name is gone; revivable from git history -> XREF: 00-infrastructure/TODO-11-lanes-and-integration.md §61 (item: "The lane code goes: `lanes.py`, `lane_bus.py`, `lane.sh`, `lane-desktop.sh`, `lane_registry.py`, `lane5/`, `mechanics/`, the lane map and registry, their hooks, tests, prompts and docs")

---

## 59. Review follow-up: Integration check scope: path equivalence, stalled checks and guest locks

**Release:** later

> **Spawned-by:** section 23 (review)
> **Spawned-by:** section 38 (review)

> **User impact:** Indirect target-dependent Make flags still collide, and the other findings below, stay in the shipped code until this section lands.

Section 23 (Integration check scope: path equivalence, stalled checks and guest locks) stopped its review chain (the spiral detector) with these findings open. Filed by `scripts/review_spawn.py`; fix them as one change, not case by case. Note: the underlying fixes landed in section 23 (`695fe1b40` and `4c58042dd`), and this section remains open as section 23's spiral-detector stop obligation (`section_commit_gate.py`) for independent follow-up verification and closure.

- [ ] Indirect target-dependent Make flags still collide
  - P2, round pass at `194cc3cfb`, `scripts/overnight/receipts.py:397-407`
  - Recommendation: Fingerprint the dependencies of externally supplied recursive definitions, or refuse receipt reuse when their target-dependent expansion cannot be established. Add a regression that changes only EXE_OPT and verifies a receipt miss.
- [ ] Inherited HIST_RECON_END can misattribute ordinary review receipts
  - P2, round pass at `194cc3cfb`, `scripts/codex-dispatch.sh:1007-1015`
  - Recommendation: Initialize HIST_RECON_END to an empty string alongside the other internal candidate state before dispatch. Set it exclusively in the validated historical reconciliation branch. Test an ordinary dirty completion with an inherited HIST_RECON_END.
- [ ] Historical index lookup failure skips completion publication
  - P2, round pass at `194cc3cfb`, `scripts/codex-dispatch.sh:1009-1010`
  - Recommendation: Compute and validate the historical index digest before launching the reviewer, or route a failed lookup through the incomplete-pass finalization path without issuing a credited receipt. Assert that a failed lookup cannot leave a completed review without its terminal notification.

- [ ] Failed HEAD resolution still permits sync to certify a truncated track
  - P2, round pass at `4e56c0ff7`, `scripts/todo-plan.py:858-859`
  - Recommendation: Confirm that HEAD names an unborn branch before allowing initialization. Refuse indeterminate HEAD resolution and add a regression for a fatal HEAD probe against a truncated committed track.
  - Fix landed in section 38 (`72579c319`): only a repository with no ref is unborn; unreviewed until the owed pass below reads it
- [ ] Repeated bare TODO prefixes still monopolize the bus lock
  - P2, performance pass at `4e56c0ff7`, `scripts/todo_fence.py:177-178`
  - Recommendation: Bound filename matching in both successor alternatives or tokenize declarations in a single linear scan. Add a regression covering repeated bare TODO prefixes without a .md suffix.
  - Fix landed in section 38 (`72579c319`), unreviewed until the owed pass below reads it: every repeat in the successor pattern is bounded (test_a_successor_line_of_unclosed_brackets_is_read_in_linear_time)

---
## 60. Review follow-up: Shadow report: bounded line alignment

> **Spawned-by:** section 31 (review)

> **User impact:** Shifted replacements retain unchanged interior lines, and the other findings below, stay in the shipped code until this section lands.

Section 31 (Shadow report: bounded line alignment) stopped its review chain (the spiral detector) with these findings open. Filed by `scripts/review_spawn.py`; all three items were subsequently implemented with regressions in `db6905ebf`, `a836bfdbb`, and `83ba2d62f` and await verification sign-off in this follow-up pass.

- [/] Shifted replacements retain unchanged interior lines
  - P2, round pass at `64f8bebaf`, `scripts/lane_bus.py:6849-6862`
  - Recommendation: Re-diff replacement spans exposed by shifts under the shared work budget, including interior equal runs. Add this reproduction on both sides of the edit limit.
- [/] Carry limit rejects valid terminated records below the cap
  - P2, round pass at `64f8bebaf`, `scripts/lane_bus.py:6413-6439`
  - Recommendation: Complete the carried record at the first applicable separator, enforce its individual limit, then process subsequent records separately. Test identical long records with different surrounding chunk offsets and trailing lines.
- [/] Git fallback materializes all diff lines before checking the deadline
  - P2, round pass at `64f8bebaf`, `scripts/lane_bus.py:7049-7053`
  - Recommendation: Parse Git output incrementally with bounded reads or chunk scans and deadline checks before materializing more records. Add a regression that expires during parsing.

> **Deferred:** Removed with the lane system (operator 2026-12-16, Q160): main builds everything and the code these items name is gone; revivable from git history -> XREF: 00-infrastructure/TODO-11-lanes-and-integration.md §61 (item: "The lane code goes: `lanes.py`, `lane_bus.py`, `lane.sh`, `lane-desktop.sh`, `lane_registry.py`, `lane5/`, `mechanics/`, the lane map and registry, their hooks, tests, prompts and docs")

---

## 61. The lane system is removed: main builds everything

**Release:** later

> **Spawned-by:** root
> **User impact:** main builds faster with nothing interrupting it, and the lane machinery stops costing sessions, reviews and landings.

Operator decision 2026-12-16 (`todo/answers.md` Q160), superseding the three interchangeable lanes of 2026-12-14 (Q153). Built by the operator's own session in `../impossible-os-lane-17`, beside the run. Kept: the SDK, Brand and Fonts sessions, the watcher, smart mechanics, the push lock, and hands-on Claude, Codex and Agy terminals.

- [x] The scripted integrator, the helper lanes and the map entries of lanes 4 to 12 are gone; the push lock stands alone (`scripts/push_lock.py`)
- [x] The parked work is dropped and its three sections are built fresh in their planned places; the focus plan is pinned whole, then the main plan follows
- [x] Every `lane/*` and `lane5/*` branch and worktree is deleted; copies in `~/backups/impossible-os-lane-branches-20261216.bundle`
- [x] `run-desktop.sh terminal <claude|codex|agy>` opens a hands-on session in its own worktree; no desktop icon carries a number
- [x] The manual lane 17 to 19 shortcuts are replaced by the three terminals
- [x] What the kept parts share leaves `scripts/lanes.py` for a small module of its own: bounded record reads, the run identity, the flock and the push lock's directory
- [x] The run starts, stops, beats and recovers with no lane map, lane bus or lane record (`run-common.sh`, `run.sh`, `heartbeat.sh`, the triage oracle)
- [x] Commits, pushes and reviews are judged with no lane identity (`.githooks/`, `.claude/hooks/`, `codex-dispatch.sh`, `review_spawn.py`, `imports.py`, `brand_contract.py`, lint)
- [x] The watcher names its targets (main, sdk, brand, fonts, the terminals) instead of numbering them
- [x] The lane code goes: `lanes.py`, `lane_bus.py`, `lane.sh`, `lane-desktop.sh`, `lane_registry.py`, `lane5/`, `mechanics/`, the lane map and registry, their hooks, tests, prompts and docs
- [x] `CLAUDE.md`, the skills and the docs describe one run, and the sections that ended with the lanes are closed
  - Closed Deferred citing this section, here and in TODO-14; sections 41, 42, 44, 52, 56 and 59 stay open for findings in code that stays. The worker-hosts plan keeps only what runs suites.
- [ ] Main finishes the review: a round over the fixes after `d7ae37c64` (`run-common.sh`, `run.sh`, `heartbeat.sh`, `run-desktop.sh`, `watcher.sh`), then performance and completion
  - Six rounds ran on 2026-12-16; the sixth one's three findings are fixed and tested, not yet read by Astra. Leave `REVIEW_BASE` unset.
- [x] Main drops the last lane stash and removes `../impossible-os-lane-17` (2026-12-22; its review records are in `~/backups/impossible-os-lane-17-records-20261222`)
  - The stash is `lane5 D08 T12 section 6 tested timer fixes` (`97e3f2baa`), kept in `~/backups/impossible-os-lane-branches-20261216.bundle`.
  - The worktree goes when no session is open in it and it holds nothing that is not on main.

**Test checkpoint:** the runner suites and `scripts/test-ai-system.sh` pass; `git grep` finds no lane code outside git history, specs and closed sections; a run started from a fresh shell builds and ships a section.
