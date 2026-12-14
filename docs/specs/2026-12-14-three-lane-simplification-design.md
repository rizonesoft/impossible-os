# Three interchangeable lanes: simplifying the lane system (2026-12-14)

Operator decision, 2026-12-14, `todo/answers.md` Q153. Built by [section 61 of the lanes roadmap](../../todo/00-infrastructure/TODO-11-lanes-and-integration.md#61-three-interchangeable-lanes-the-lane-system-without-the-integrator).

## Why

On 2026-12-14 the lane machinery took the day. The scripted integrator was still at 1 of 10 shadow cycles after a day of fixes to its own scoring; lane 14 sat blocked for six hours on a bus bug; main spent hours integrating handoffs while lanes waited; lane 10 worked only on the machinery. The product came from main building sections and from lanes building sections, never from the integration layer between them.

## Target

- **Main** (Claude) builds the focus plan one section after another and lands every worker handoff by hand at its section boundaries. Nothing else lands work.
- **Three interchangeable worker lanes, `lane-1`, `lane-2`, `lane-3`.** At most three active at once. Each is given a pin (focus-plan phases or named sections) in `.conclave/lanes.toml` when it starts; re-pointing a lane is one edit of the map. No lane is special.
- **Manual lanes 4, 5 and 6.** The hands-on operator lanes 17 (Claude), 18 (Codex) and 19 (Gemini) are renumbered 4, 5 and 6, so the numbers read: main, workers 1 to 3, manual 4 to 6.
- **Per-lane engine.** Each lane names its engine and model in the map (`agy` Gemini, `codex`, or `claude`), so when one provider's quota runs low that lane switches with one line.
- **Kept:** the lane bus core (claims, file leases, handoffs, fix requests, the blocking wait), `lane.sh start|stop|status`, pins, the watcher, smart mechanics, the SDK and Brand campaigns, the review chain and every commit and push gate.
- **Removed (kept in git history, revivable):** the scripted integrator (`scripts/overnight/integrate.py`, its `serve` daemon, shadow ledger, culprit judge, integration read, their tests and docs); the helper-lane machinery for lanes 4 to 8 (piles, `[helpers]` admission, `scripts/lane5/`); the temporary lanes 11 to 14 and their special cases; the lane 10 mechanics session (`scripts/mechanics/`, its shortcut and brief) and `todo/lane-test-plan.md`; Codex-lane special cases that the per-lane engine replaces.

## Order

1. **Drain.** Main lands every pending handoff. Lane 10 pushes its in-flight work and stops. Lanes 11 to 14 finish or hand off their current section and stop; the watcher verifies each branch has nothing unlanded on origin/main before it is retired.
2. **Inventory.** List every file, test, hook, doc page, CLAUDE.md and skill passage, roadmap section and lane-map entry that names the integrator, helpers, lanes 4 to 14 or the mechanics session.
3. **Remove in small commits,** each with the gates green. A removed mechanism takes its tests and docs with it in the same commit. Roadmap sections for removed machinery are closed as Deferred with this design as the reason, never deleted.
4. **Clean up** each removed lane's worktree, branch and desktop shortcut only after its branch has nothing unlanded on origin/main and its worktree no uncommitted work.
5. **Restart** `lane-3` pinned to focus-plan phases 4 to 7 (lane 14's work: the look); `lane-1` and `lane-2` start when there is work and quota.

## Reversal cost

Reviving the integrator or helper lanes means restoring them from git and re-reviewing them against the then-current lane bus: about a day per mechanism.
