<!-- docs: covers=todo/00-infrastructure/TODO-08-automation-hardening.md sources=scripts/lanes.py,.conclave/lanes.toml reviewed=2026-11-28 -->
# Parallel Lanes: 4-Lane Antigravity System

Impossible OS supports four concurrent Antigravity CLI (`agy`) lanes, all launched with the Orchestrator model (`gemini-pro-orchestrator-neon` / `Orchestrator (Neon)` by default, honoring the unified `/model` Orchestrator planner/executor configuration in `~/.gemini/antigravity-cli/settings.json` and never passing `--effort`) and coordinated directly through the local inter-lane bus without going through Heliograph.

## Topology

| Lane | Worktree | Branch | Role | Domain Affinity |
| --- | --- | --- | --- | --- |
| `main` (`orchestrator`) | `.` (primary tree) | `main` | Sole integrator, full builder/tester, pusher, ecosystem gateway | Remaining / cross-domain sections |
| `lane-1` | `../impossible-os-lane-1` | `lane/lane-1` | Worker | `01-boot-platform` through `05-storage-filesystems`, `07-networking`, `16-architecture-ports` |
| `lane-2` | `../impossible-os-lane-2` | `lane/lane-2` | Worker | `09-desktop-shell`, `10-platform-services`, `11-apps`, `12-user-platform-sdk`, `13-tools-accessories` |
| `lane-3` | `../impossible-os-lane-3` | `lane/lane-3` | Worker | `00-infrastructure`, `06-desktop-foundation`, `08-graphics-ui`, `14-host-tools`, `15-installer-release`, `17-polish-hardening`, `18-future-research` |

Claude Code (`claude`) remains strictly single-lane on `main` via `scripts/run.sh`.

## Direct Local Communication and Anti-Clash Leases

- Inter-lane state lives under `$XDG_STATE_HOME/impossible-os/lanes/`: top-level `<lane>.json` files hold worker heartbeats and active `leased_paths`, while `bus/` holds `claims.json`, `handoffs.json`, `ecosystem.json`, `main.json`, and `messages/<lane>.jsonl` guarded by `bus.lock` (`fcntl.flock`). Claims are persisted in `claims.json` first and worker `<lane>.json` records are rebuilt/reconciled against them; explicit `lane_bus.py ack <lane> --ids ...` and flush-before-ack `poll --ack` prevent lost steering messages on broken pipes.
- `.conclave/lanes.toml`, `/proc` process-ancestry identity checks (`lanes.caller_identity()`), and `scripts/lanes.py` enforce branch identity (`lane/<lane>`), caller identity, and dynamic path leases at commit time through `.githooks/pre-commit`: a worker cannot commit without an active lease, on a wrong/detached branch, in another worker's worktree, or override with `SKIP_LANE_CHECK=1`, and `main` cannot commit over paths held by a live worker until `integrate-begin` transfers ownership cleanly. (Because all lanes share one OS user account and `$XDG_STATE_HOME`, process-ancestry and tmux ownership checks guard against accidental cross-lane/cross-clone mixups rather than hostile multi-user escalation.)
- Workers prefer ready sections matching their domain affinity in `scripts/lane_bus.py claim-next` and automatically overflow to other disjoint ready sections so all three workers stay busy without file conflicts.
- Each lane can start independently. If the Orchestrator is offline, a worker may claim and prepare at most one non-overlapping slice (`claim-next` returns exit `3` with `waiting-for-orchestrator` once capped) until `main` integrates it.

## Execution Split and Ecosystem Boundaries

- **Workers (`lane-1`, `lane-2`, `lane-3`):** implement sections on `lane/<lane>`, run fast lint/syntax/targeted checks plus Astra `plan` and `round` worktree pre-screen passes via `scripts/codex-dispatch.sh` (verified on `handoff` via `manifest.jsonl`, `.done` status `0`, and transcript `HIGHEST:`/`Turn completed` checks before `main` runs its authoritative Astra chain), commit locally with `SKIP_COUNT=1`, and submit `scripts/lane_bus.py handoff`. Workers inspect `../SDK`, `../Brand`, sibling apps, `todo/imports.json`, `docs/design/brand-contract.json`, `TODO-13`, and `TODO-15` read-only so they know what exists ecosystem-wide, and send immediate mid-slice requests (`scripts/lane_bus.py ecosystem-request <lane> --target sdk|brand|apps|heliograph --kind feature|propose|asset|needs|pull|bug --summary "..." [--blocking]`) or `--ecosystem-request` attachments whenever an unbuilt/unsynced SDK or Brand capability is needed. Workers are blocked by `.githooks/pre-push` from pushing, never run full builds or QEMU smoke matrices, never stamp final `[x]` rows in `todo/`, never call `helio`, and never edit orchestrator-only shared surfaces (`todo/imports.json`, `docs/design/brand-contract.json`, `docs/design/brand-requests.json`, `helio.conf`, `.conclave/lanes.toml`, `.conclave/reviewers.toml`, `todo/implementation-plan.md`, `TODO-13`, `TODO-15`).
- **Orchestrator (`main`):** integrates `ready` (or interrupted `integrating` / `rolling-back`) worker handoffs (`integrate-begin` -> `git merge --ff-only` / `git cherry-pick` -> `integrate-record --shas` -> full build/tests/QEMU + `main`-manifest Astra chain -> `[x]` stamps and `todo-plan.py --sync` -> push `origin/main` + `ci-wait.py` -> `integrate-done` verifying current `main` tip, reverse `patch-id` non-reversion, and net content survival; or `integrate-rollback-begin` -> newest-first revert of persisted `integrated_shas` -> `integrate-reject`), dispatches idle workers, and serves as the sole gateway to sibling repositories (`helio`, `scripts/imports.py` for Impossible SDK/apps, and `docs/design/brand-contract.json` / `brand-requests.json` for Impossible Brand), resolving worker requests with `ecosystem-resolve` (which notifies the requesting worker directly via `ecosystem_resolved`). `scripts/agy-hook-bridge.py` suppresses `heliograph_inbox.py` in worker sessions while injecting `scripts/lane_bus.py hook-inbox` into all four lanes.

## Self-Healing, Self-Improving, and Direct Operator Steering

- **Self-healing and self-aware supervision:** `scripts/overnight/lane-heartbeat.sh` refreshes heartbeats, preserves armed crash-recovering claims within the backoff recovery window, restarts dead sessions with exponential backoff while armed, writes `$XDG_STATE_HOME/impossible-os/lanes/sessions/<lane>/health.json` telemetry, and runs `lane_bus.py reap-stale --apply` on `main` to heal abandoned claims, reconcile `<lane>.json` leases against `claims.json`, flush crashed landing/ecosystem notifications, or recover interrupted integration/rollback transitions. `main` and `operator` may send `steer` instructions via `lane_bus.py message`; workers direct `note|heal|improve|optimize` feedback to `main`.
- **Full keyboard and mouse control across all 5 lanes:** Every tmux runner session (single-lane `scripts/run.sh` for Claude/agy plus all 4 Antigravity lanes in `scripts/lane.sh`) enforces fail-closed `IMPOSSIBLE_OS_PRIMARY_ROOT` session ownership, pins its initial writer pane ID (`IMPOSSIBLE_OS_WRITER_PANE`), initializes `history-limit 50000` before creating the pane along with `mouse on`, `focus-events on`, `extended-keys on`, and `set-clipboard on`, attaches read-write (`attach`, never `-r`), rechecks interactive attachment immediately before sending any pinned-pane idle nudge, and supports direct command injection into 1 or all 4 Antigravity lanes via `bash scripts/lane.sh send <lane|all> "<instruction>"` (refused from worker checkouts or worker process trees).

## Launchers and Desktop Shortcuts

```bash
bash scripts/lane.sh setup-worktrees
bash scripts/lane.sh start orchestrator    # or lane-1 | lane-2 | lane-3 | all
bash scripts/lane.sh status
bash scripts/lane.sh attach lane-1
bash scripts/lane.sh send all "focus on review findings first"
bash scripts/lane.sh stop all
bash scripts/lane-desktop.sh install       # creates the 4 Desktop Gemini campaign shortcuts
```

## Switching Between Single-Lane Claude Campaign and 4-Lane Gemini

- Single-lane `scripts/run.sh` (Claude Code or standalone `agy`) and 4-lane `scripts/lane.sh` share `RUN_MAIN_LOCK` (`main-runner.lock`) and refuse to start concurrently: stopping all 4 Gemini lanes (`bash scripts/lane.sh stop all`) clears their armed markers and reaps any abandoned worker or solo `main` claims before `bash scripts/run.sh start`, while stopping the single-lane campaign (`bash scripts/run.sh stop`) clears `sequencer-armed` and `run-session` locks before `bash scripts/lane.sh start`.
- `bash scripts/run.sh start` refuses while any 4-lane Gemini session is running/armed or any handoff is mid-integration (`integrating` / `rolling-back`); queued `ready` worker handoffs remain safely parked on their `lane/<lane>` branches and their `leased_paths` stay protected from single-lane edits on `main` until Gemini Orchestrator integrates or releases them.
