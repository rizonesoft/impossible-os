---
schema_version: 1
id: worker-hosts
domain: 00-infrastructure
status: active
title: "TODO-14 -- Worker Hosts"
---

# TODO-14 -- Worker Hosts

> **Goal:** Suites run on two more Ubuntu machines so the main host keeps its CPU for main's builds, tests and boot matrix: `bosun-srv` (the Bosun-PC laptop, 12 GB) and `conclave-srv` (7 GB, which keeps Conclave) take suites, and the Windows 11 parity inventory runs on Azure beside the Windows 11 reference VM. Design and measurements: [the worker-host plan](../../docs/specs/2026-12-08-bosun-pc-offload-design.md). The order across this file is [the worker-hosts plan](../weekend-plan.md); since the three-lane system (2026-12-14, `todo/answers.md` Q153) there is no integrator and no helper lane.

## Inputs

- [docs/specs/2026-12-08-bosun-pc-offload-design.md](../../docs/specs/2026-12-08-bosun-pc-offload-design.md) -- the plan, the lane split and the 2026-12-08 load measurements
- [TODO-11-lanes-and-integration.md](TODO-11-lanes-and-integration.md) -- section 61, which removed the lanes these hosts were first meant to carry
- [docs/infrastructure/development-tooling.md](../../docs/infrastructure/development-tooling.md) -- the host bootstrap contract (`scripts/setup.sh`)

## Implementation Order

| ⭐  | Order | Section | Deliverable                                                                                    | Depends On                   | Status |
| --- | :---: | :-----: | ---------------------------------------------------------------------------------------------- | ---------------------------- | :----: |
| ⭐  |   1   |   §1    | bosun-srv: Ubuntu Server install and tailnet join                                              | none                         |  [x]   |
| ⭐  |   2   |   §2    | bosun-srv: provisioning, zram and the toolchain                                                | §1                           |  [ ]   |
| ⭐  |   3   |   §3    | conclave-srv: zram, toolchain and a memory fence around Conclave                               | none                         |  [ ]   |
| ⭐  |   4   |   §4    | Suites run on a worker host through a remote runner                                            | §2                           |  [ ]   |
| ⭐  |   5   |   §5    | Lanes run on a worker host, with the lane bus kept on the main host                            | §2, §3                       |  [/]   |
| ⭐  |   6   |   §6    | The Azure Windows 11 reference VM and the inventory capture's Linux home                       | none                         |  [ ]   |
| ⭐  |   7   |   §7    | The lanes move to their hosts, measured before and after                                       | §4, §5, §6                   |  [/]   |
| ⭐  |   8   |   §8    | The integrator trial and its rollout                                                           | §7, TODO-11 §21, TODO-11 §25 |  [/]   |
| ⭐  |   9   |   §9    | The integrator reads each batch before it lands                                                | §7                           |  [x]   |
| ⭐  |  10   |   §10   | The integration read goes live after its replay                                                | §9                           |  [/]   |
| ⭐  |  11   |   §11   | Review follow-up: The integrator reads each batch before it lands -- 31 left at the review cap | §9                           |  [/]   |

## 1. bosun-srv: Ubuntu Server install and tailnet join

> **Spawned-by:** root

> **User impact:** The main host can now provision the laptop over the tailnet. Lane work stays on its current hosts until the measured move in section 7.

- [x] The operator confirmed that Windows data was saved or unnecessary. All four logical CPUs of the i5-4210U expose VT-x and the kernel provides `/dev/kvm`.
- [x] Ubuntu Server 26.04.1 LTS runs as `bosun-srv` with account `bosun`, active OpenSSH and an LVM root on `ubuntu-vg/ubuntu-lv` that fills the volume group (466 GB).
- [x] APT is current: zero pending upgrades and a clean `dpkg --audit`. `visudo -c` passes, `sudo -kn id -u` returns 0, and Ubuntu Pro is attached (ESM apps, ESM infra, Livepatch).
- [x] Tailscale runs as `bosun-srv.tail24b926.ts.net` (100.111.87.61). The Windows device and the first install's node are gone, and the Windows peer list shows no `bosun-pc`.
- [x] The WSL key `conclave-wsl-20260815` and the Windows key `conclave-windows-20260902` are authorized; `ssh bosun-srv true` and strict batch login succeed without a password.

> **Test runner:** `timeout -k 3s 30s bash -ec 'set -o pipefail; ssh -G bosun-srv 2>/dev/null | grep -Fx "hostname bosun-srv.tail24b926.ts.net"; exec ssh -o ConnectTimeout=8 -o BatchMode=yes -o StrictHostKeyChecking=yes bosun-srv "$1"' check 'test "$(hostname)" = bosun-srv && test "$(id -un)" = bosun && test "$(findmnt -no SOURCE /)" = /dev/mapper/ubuntu--vg-ubuntu--lv && test -c /dev/kvm && test "$(sudo -kn id -u)" = 0 && systemctl is-active ssh && systemctl is-active tailscaled && tailscale status --json | jq -e ".BackendState == \"Running\" and .Self.DNSName == \"bosun-srv.tail24b926.ts.net.\""'`
> **Notes:**
>
> - On 2026-12-12 the main host verified the same SSH host key over the LAN and tailnet. The reinstall changed the host key; on 2026-12-13 both the WSL and the Windows `known_hosts` were updated to the new key for the tailnet name, its address and the LAN address 192.168.110.13.
> - 2026-12-13 reinstall: a reboot part way through the release upgrade left the host with no network and no `sudo`. The operator reinstalled 24.04.5, then the release upgrade ran again inside tmux to 26.04.1 (kernel 7.0.0-48). The installer's 100 GB root was grown to the whole volume group, the sudoers file is now `/etc/sudoers.d/90-bosun`, and the Ubuntu Pro token is in the Conclave vault.
> - The new node joined as `bosun-srv-1` and was renamed to `bosun-srv` through the Tailscale API. The 2026-12-12 stamp said eight logical CPUs: that check counted two `vmx` lines per CPU in `/proc/cpuinfo`.
> - For `bosun`, `sshd -T` reported public key and password login enabled on wildcard IPv4 and IPv6 listeners. UFW was inactive. The account has unrestricted passwordless sudo for provisioning.
> - Automatic power-on after AC loss remains unverified. See phase 0 of the [worker-host plan](../../docs/specs/2026-12-08-bosun-pc-offload-design.md). Section 2 owns lid handling and the toolchain; the lid switch was set to ignore ahead of it on 2026-12-13 (`/etc/systemd/logind.conf.d/lid.conf`, sleep targets masked) and `provision.sh` must still reproduce that.
> **Verified:** 2026-12-13 | commit `67eaf06b1` | 5/5 items | reinstalled host re-verified: test runner exited 0, live SSH and uncached sudo passed, `dpkg --audit` clean, zero pending upgrades | lint 0 errors
> **Quality reviewed:** 2026-12-12 | Codex 8x (plan, round 4x, performance 2x, completion) | 1 P1 + 1 P2 + 4 P3 resolved, 0 open | scope: N/A (operator installation and host verification)

## 2. bosun-srv: provisioning, zram and the toolchain

**Release:** later

> **Spawned-by:** root
> **User impact:** a worker host the session cannot rebuild from the repository drifts from the main host and fails gates the main host passes.

Done by the session over ssh, as a checked-in script (`scripts/hosts/provision.sh <host>`) so `conclave-srv` and any later host get the same steps.

- [ ] The hardware is recorded in the plan (cores, threads, disk; RAM is 12 GB)
- [ ] The lid switch is ignored (`HandleLidSwitch=ignore`, `HandleLidSwitchExternalPower=ignore` in `/etc/systemd/logind.conf`) and the host never suspends
- [ ] zram is on: `zram-tools` with `ALGO=zstd` and `PERCENT=50`, and `vm.swappiness=100` so pages go to zram before the disk swap
- [ ] The repository is cloned to `~/impossible/OS`, and `bash scripts/setup.sh` then `bash scripts/setup.sh --verify` pass
- [ ] `agy` and Codex are installed with the main host's model pin; Codex signs in with `codex login --device-auth`, and agy's token is copied over ssh if it has no headless sign-in
- [ ] `python3 scripts/overnight/tests/run_all.py` passes on bosun-srv
- [ ] `provision.sh` is idempotent: a second run changes nothing and says so

## 3. conclave-srv: zram, toolchain and a memory fence around Conclave

**Release:** later

> **Spawned-by:** root

**Needs:** operator

> **User impact:** suites on the Conclave host must never starve the judge and services the runner relies on.

The same provisioning as section 2, plus a limit that keeps suites off Conclave's memory. The operator grants sudo for the `venom` user (or types the password at the step).

- [ ] `scripts/hosts/provision.sh conclave-srv` runs: zram on, toolchain verified, agy and Codex signed in
- [ ] Suites run in a systemd slice (`impossible-suites.slice`) with `MemoryHigh=4G` and `MemoryMax=4.5G`, so Conclave's services keep their memory
- [ ] A check reads Conclave's health (its services running and the judge answering) before and after a suite runs, and the watcher digest reports it

## 4. Suites run on a worker host through a remote runner

**Release:** later

> **Spawned-by:** root
> **User impact:** the runner and pre-push suites are the heaviest load on the main host; each control-plane push spent about 40 minutes in them on 2026-12-08.

Phase 2 of the plan.

- [ ] `scripts/remote_run.sh <host> -- <command>` pushes the commit under test to a bare repository on the host, runs the command in a scratch worktree, streams its output and returns its exit status
- [ ] The remote side runs under `setsid` and is stopped as a group on timeout or interrupt; nothing outlives the call
- [ ] `.githooks/pre-push` runs the control-plane suite through it when `IMPOSSIBLE_OS_REMOTE_RUN` names a host that answers within 5 s; otherwise locally, as today
- [ ] A remote failure blocks the push like a local one; only an unreachable host falls back
- [ ] Tests with a fake remote (a local bare repository and an `ssh` shim) cover pass, fail, timeout and unreachable

## 5. Lanes run on a worker host, with the lane bus kept on the main host

> **Spawned-by:** root
> **User impact:** a lane's CPU and memory leave the main host only when the whole lane moves, and the lanes must still share one bus.

Phase 3 of the plan.

- [/] `.conclave/lanes.toml` takes a `host` key per lane; absent means local
- [/] A remote lane calls the bus through `ssh <main host> python3 scripts/lane_bus.py ...` (`IMPOSSIBLE_OS_PRIMARY_HOST`), so claims, leases and handoffs keep their file-locked implementation
- [/] The lane's worktree lives on its host and its branch is pushed to the main host's repository, where handoff and integration read it as they read a local branch
- [/] `lane.sh start|stop lane-N` acts on the lane's host over ssh, and the watcher's `check.sh` reads remote panes
- [/] The lane suites run with a fake remote host (an `ssh` shim under a separate `HOME`) through claim, expand-lease, handoff and the landed reset

> **Deferred:** Removed with the lane system (operator 2026-12-16, Q160): main builds everything and the code these items name is gone; revivable from git history -> XREF: 00-infrastructure/TODO-11-lanes-and-integration.md §61 (item: "The lane code goes: `lanes.py`, `lane_bus.py`, `lane.sh`, `lane-desktop.sh`, `lane_registry.py`, `lane5/`, `mechanics/`, the lane map and registry, their hooks, tests, prompts and docs")

## 6. The Azure Windows 11 reference VM and the inventory capture's Linux home

**Release:** later

> **Spawned-by:** root

**Needs:** operator

> **User impact:** the Windows 11 parity inventory needs a pinned Windows reference, and the laptop that held one is becoming bosun-srv.

The VM bills while it runs and needs eligible Windows 11 licensing, so the operator creates it and stops it between capture sessions.

- [ ] The operator creates the Windows 11 VM on a nested-virtualization size (Dv3 or Ev3 and later); its image version is recorded in the inventory
- [ ] The inventory capture's Linux home is chosen and recorded: a small Azure Linux VM beside it, or WSL2 inside it
- [ ] The inventory capture scripts reach the VM from that home, and one capture runs end to end

## 7. The lanes move to their hosts, measured before and after

> **Spawned-by:** root
> **User impact:** the move is the point of this file: main's host gets its CPU back and lanes stop timing out under load.

- [/] The main host is measured first (per-cgroup CPU over 20 s, load, swap, as on 2026-12-08)
- [/] Worker lanes 1 to 3 run on bosun-srv; `host` keys set in `.conclave/lanes.toml`
- [/] Each moved lane claims, hands off and lands one section through main
- [/] The main host is measured again; the before and after go in the plan and in `todo/answers.md` with the final lane counts

> **Deferred:** Removed with the lane system (operator 2026-12-16, Q160): main builds everything and the code these items name is gone; revivable from git history -> XREF: 00-infrastructure/TODO-11-lanes-and-integration.md §61 (item: "The lane code goes: `lanes.py`, `lane_bus.py`, `lane.sh`, `lane-desktop.sh`, `lane_registry.py`, `lane5/`, `mechanics/`, the lane map and registry, their hooks, tests, prompts and docs")

## 8. The integrator trial and its rollout

> **Spawned-by:** root
> **User impact:** today main lands every handoff by hand at its own boundaries, so finished lane work waits until main is steered.

The integrator is built ([live batches](TODO-11-lanes-and-integration.md#24-the-scripted-integrator-lands-live-batches)) but has never run: its shadow record reads 0 of 10. This section runs the trial and the switch, once the runner hands it integration ([§21](TODO-11-lanes-and-integration.md#21-the-runner-hands-integration-to-the-integrator)) and it starts with the lanes ([§25](TODO-11-lanes-and-integration.md#25-the-integrator-names-a-red-batchs-culprit-and-starts-with-the-lanes)).

- [/] Shadow 10 handoffs landed through main with zero disagreement (fix + 3 more on any disagreement), logging report-only `integration-read` verdicts beside each landing
- [/] Switchover turns on live landing and `integration-read` together, landing 3 handoffs with main not integrating them; each is checked against what main would have landed
- [x] A red batch is caught and its culprit named once, on a real or a staged handoff (verified on a staged 2-member batch in `test_section8_integrator_rollout.py`)
- [/] The rollout outcome is recorded in `todo/answers.md` (plan in Q152), and main's own integration step is left only for `route: main` handoffs

- [x] Mechanics can observe shadow work but cannot land live batches (resolve primary checkout in `integrate.py` bus helper with linked-worktree regression)
  - P2, plan pass at `f9e5e6c9e`, `scripts/overnight/integrate.py:1495-1503`
  - Recommendation: Use mechanics for shadow-only cycle execution. Start the persistent daemon from the synchronized primary checkout, or explicitly resolve the primary checkout for authorized bus operations. Add a linked-worktree regression covering promotion and an actual live begin.
- [x] A base mismatch can permanently prevent automatic promotion (replay unmatched terminal handoffs solo on the runner's recorded decision base in shadow step)
  - P2, plan pass at `f9e5e6c9e`, `scripts/overnight/integrate.py:1440-1448`
  - Recommendation: Coordinate shadow observations with the runner's actual decision base. Define an evidence-preserving recovery for unmatched terminal decisions, such as replay against the recorded immutable base, and monitor report --json for unresolved and uncounted rows throughout the trial.
- [x] Main can still reject ordinary ready handoffs during live operation (guard ready-state rejection in `lane_bus.py` under the live lease and align `orchestrator.md`)
  - P2, plan pass at `f9e5e6c9e`, `scripts/lane_bus.py:8998-9003`
  - Recommendation: Apply the same live ownership rule to direct ready-state rejection under the bus lock, preserving existing attempt recovery and route-main handling. Align the orchestrator prompt before promotion and test both ordinary and deferred handoffs.

- [x] Obsolete plan failures can still authorize live promotion (rev-1 plan failures marked unresolved in comparison until re-evaluated under rev 2)
  - P2, completion pass at `c7bf601fe`, `scripts/overnight/integrate.py:4127-4135`
  - Recommendation: Exclude superseded verifier-policy failures from admission until reevaluated, regardless of the runner outcome. Schedule their replay before accepting a passing record and test a rejected historical plan failure as the tenth agreement.
- [x] Ordinary shadow attempts can exhaust recovery before the first replay (terminal replay observations explicitly tagged and counted separately from ready-batch runs)
  - P2, completion pass at `c7bf601fe`, `scripts/overnight/integrate.py:4098-4111`
  - Recommendation: Mark terminal replay observations explicitly and count only those toward REPLAY_MAX_ATTEMPTS. Add a regression with five inconclusive ready-batch observations followed by a terminal decision on that base.
- [x] Contention during final lease renewal leaves failed ownership active (lease finalizer clears live.json if final renewal raises, preserving the exception)
  - P2, completion pass at `c7bf601fe`, `scripts/overnight/integrate.py:451-456`
  - Recommendation: Clear the existing lease if final publication fails, preserving the original exception. Exercise contention specifically during the successful-call final renewal after an initial publication.

- [x] Cached pre-repair agreements can still authorize live promotion (include shadow verifier revision in comparison cache key so pre-repair caches invalidate)
  - P2, reconciliation pass at `eea9bec12`, `scripts/overnight/integrate.py:4457-4464`

---

> **Deferred:** Removed by the three-lane system (operator 2026-12-14, Q153): the scripted integrator is gone and main lands every handoff by hand; revivable from git history -> XREF: 00-infrastructure/TODO-11-lanes-and-integration.md §61 (item: "The lane code goes: `lanes.py`, `lane_bus.py`, `lane.sh`, `lane-desktop.sh`, `lane_registry.py`, `lane5/`, `mechanics/`, the lane map and registry, their hooks, tests, prompts and docs")

## 9. The integrator reads each batch before it lands

> **Spawned-by:** root
> **User impact:** today main reads every handoff's diff before landing it and sends back what does not fit; the integrator runs only the mechanical gates, so a handoff that passes every test but fits main badly would land unread.
> **Verified:** 2026-12-14 (`51d6436ce`, `ruff check` clean)
> **Test runner:** `pytest -q scripts/overnight/tests/test_integration_read.py scripts/overnight/tests/test_integrate.py scripts/overnight/tests/test_section8_integrator_rollout.py scripts/overnight/tests/test_integrate_culprit_and_lifecycle.py && pytest -q scripts/overnight/tests/test_mechanics.py` (37 passed in `test_integration_read.py`; 316 passed total)
> **Quality reviewed:** 2026-12-14 (`51d6436ce`, Astra 23 passes across plan, rounds 1-6, performance, and completion; performance approved clean, all P1/P2 completion findings fixed with regressions)
> **Notes:** Registered `integration-read` in `scripts/mechanics.py` and wired one-call-per-batch integration fit checks in `scripts/overnight/integrate.py` (report-only in shadow, acting via `integrate-reject --stage integration-read` once approved by replay in `.conclave/mechanics.json`), plus deterministic `git merge-tree` sequential commit-order replay verification in `scripts/overnight/replay/mechanics/replay.py`.

Operator decision 2026-12-14: the integrator gets the integration read that main does today, through the Conclave judge (provider routing per use, Claude Code as the fallback), so main can leave integration without lowering the bar. It is an integration check, not a review: Astra stays the only reviewer of a section's own correctness, and the read asks only whether the batch fits main.

- [x] A judge use `integration-read` returns fit or reject, with evidence, for each handoff in a batch (registered in `scripts/mechanics.py` and `scripts/overnight/integrate.py`)
  - It checks conflicts with other sections or main, drift from a cited design spec, scope outside the section, and changed shared contracts (ABI, lane map, plan, orchestrator-only files)
- [x] Kernel and boot handoffs (`DEEP_PATHS`) get the deeper read; one judge call per batch
- [x] A reject goes back through `integrate-reject` at stage `integration-read`, so the lane gets an ordinary fix request
- [x] The read ships report-only: it records what it would have rejected beside each batch, and rejects nothing
- [x] Its spend counts against the judge's daily cap; a judge failure lands the batch on the mechanical gates alone

## 10. The integration read goes live after its replay

> **Spawned-by:** root
> **User impact:** until this lands, the integration read only reports; this section is the switchover, kept separate so it is not forgotten once section 9 ships.

Operator decision 2026-12-14: prove the read before it acts, and make the switchover its own section. The read runs report-only beside section 8's shadow on the same handoffs, and turns on with the integrator's own switchover.

- [/] Build the replay set: past handoffs main sent back or reverted, from the lane bus history, each with its known answer
- [/] Run `integration-read` over the replay set and record the result in `.conclave/mechanics.json`
- [/] Compare its report-only verdicts on the shadow handoffs with main's own reads, and record agreement and misses in `todo/answers.md`
- [/] Switch the read to acting (rejects become fix requests) once the replay passes, recorded with what reversing it costs
- [/] Main stops its own diff read for integrator-landed batches, keeping it only for `route: main` handoffs

> **Deferred:** Removed by the three-lane system (operator 2026-12-14, Q153): the scripted integrator is gone and main lands every handoff by hand; revivable from git history -> XREF: 00-infrastructure/TODO-11-lanes-and-integration.md §61 (item: "The lane code goes: `lanes.py`, `lane_bus.py`, `lane.sh`, `lane-desktop.sh`, `lane_registry.py`, `lane5/`, `mechanics/`, the lane map and registry, their hooks, tests, prompts and docs")

## 11. Review follow-up: The integrator reads each batch before it lands

> **Spawned-by:** section 9 (review)

> **User impact:** A failed correction read clears the original disagreement, and the other findings below, stay in the shipped code until this section lands.

Section 9 (The integrator reads each batch before it lands) reached its review cap with these findings open. Filed by `scripts/review_spawn.py`; fix them as one change, not case by case.

- [/] A failed correction read clears the original disagreement
  - P2, round pass at `a07d06a73`, `scripts/overnight/integrate.py:5246-5253`
  - Recommendation: Keep a rejected read unresolved until a subsequent explicit fit on the same head and decision base supersedes it. Record unavailable correction reads as inconclusive and test retry after a judge failure.
- [/] Replay accepts a candidate that replaces the worker's change with a different value
  - P2, round pass at `a07d06a73`, `scripts/overnight/replay/mechanics/replay.py:1015-1023`
  - Recommendation: Verify the historical candidate against recorded integration commits or a deterministic reconstruction of the batch. Add regressions for conflicting replacements with identical removals and partially incorporated multi-file handoffs.
- [/] Mechanical observations qualify as the integration-read replay sample
  - P2, round pass at `a07d06a73`, `scripts/overnight/replay/mechanics/replay.py:924-935`
  - Recommendation: Derive replay membership from the same qualifying fitting-read rows and correction requirements used for live admission. Use the authoritative landing classification and reject unresolved samples before calling the judge. Test missing reads, rejected reads and mixed historical ledgers.
- [/] A context-only first slice still counts as substantive contract evidence
  - P2, round pass at `a07d06a73`, `scripts/overnight/integrate.py:1156-1167`
  - Recommendation: Track whether an emitted slice contains substantive changed hunk lines. Prioritize those lines over context when space is tight and mark the essential path omitted if none fit. Add a one-slot regression with long leading context.
- [/] Adapted batch landings hide unresolved read rejections
  - P2, completion pass at `e3a37e425`, `scripts/overnight/integrate.py:2632-2637`
  - Recommendation: Collect unresolved explicit read rejections independently of mechanical sample eligibility. Add an adapted multi-member landing regression covering comparison and admission.
- [/] Replay accepts changes applied to the wrong location
  - P2, completion pass at `e3a37e425`, `scripts/overnight/replay/mechanics/replay.py:1088-1096`
  - Recommendation: Verify recorded integration commits or deterministically reconstruct the batch and compare resulting trees. Add regressions for identical statements in different functions and partially incorporated repeated edits.
- [/] Replay bypasses authoritative landing classification
  - P2, completion pass at `e3a37e425`, `scripts/overnight/replay/mechanics/replay.py:957-963`
  - Recommendation: Share the authoritative landing classification with live comparison, using the same pinned main tip and bounded deadline. Refuse reverted or undecidable qualifying samples before judge calls.
- [/] Replay trusts unverified scope evidence from the cases file
  - P2, completion pass at `e3a37e425`, `scripts/overnight/replay/mechanics/replay.py:1101-1127`
  - Recommendation: Construct replay members from authoritative bus records after verifying their identities and revisions. Reject conflicting case metadata and test altered leases and section references.
- [/] Historical replays count as new post-correction landings
  - P2, completion pass at `92ff5a513`, `scripts/overnight/integrate.py:2669-2681`
  - Recommendation: Bind the correction boundary to authoritative landing chronology and count only distinct handoffs that actually landed after the correction. Add a regression with three older landings replayed afterward.
- [/] A solo retry can clear a batch-specific disagreement
  - P2, completion pass at `92ff5a513`, `scripts/overnight/integrate.py:5516-5520`
  - Recommendation: Reconstruct the original ordered batch at its decision base for correction reads and require matching member identities and heads before superseding a batch rejection. Test a conflict that disappears when either member is read alone.
- [/] Replay accepts fit labels for historically rejected members
  - P2, completion pass at `92ff5a513`, `scripts/overnight/replay/mechanics/replay.py:1057-1062`
  - Recommendation: Validate each expected verdict against that member's authoritative outcome. If mixed batches are supported, derive outcomes per member and reject inconsistent labels before calling the judge.
- [/] Shadow report passes with zero qualifying integration reads
  - P2, completion pass at `92ff5a513`, `scripts/overnight/integrate.py:2682-2688`
  - Recommendation: Include both fitting-read thresholds in the Q152 shadow pass result, or expose a distinct mechanical result and make report use the full shadow qualification. Include read disagreements in its human-readable diagnostics.
- [/] The roadmap still makes section 9 depend on completing section 8
  - P2, completion pass at `92ff5a513`, `todo/00-infrastructure/TODO-14-worker-hosts.md:31`
  - Recommendation: Remove the section 8 completion prerequisite from section 9 and record the parallel rollout relationship consistently with Q152.
- [/] [plan-delivery] Correction retries can lose the original rejected batch
  - P2, completion pass at `5f43d3774`, `scripts/overnight/integrate.py:5467-5483`
  - Recommendation: Retain the originating observation for each unresolved rejection and reconstruct retries from its ordered members and heads. Prevent a rejection in another context from replacing it. Exercise the complete retry sequence through _step().
- [/] [plan-delivery] Replay accepts incorrect labels for additional reverted handoffs
  - P2, completion pass at `5f43d3774`, `scripts/overnight/replay/mechanics/replay.py:961-967`
  - Recommendation: Include every historical case member in the authoritative landing scan and refuse replay when any included landing is undecided. Add a fixture with a reverted member outside the qualifying shadow sample.
- [/] [plan-delivery] The shared-contract classifier omits the repository's canonical ABI contract
  - P2, completion pass at `5f43d3774`, `scripts/overnight/integrate.py:841-859`
  - Recommendation: Include the canonical ABI artifact, its user facade and owning generator in shared-contract classification. Test a clean-picking handoff against a changed ABI contract on main and verify substantive evidence or mechanical-only fallback.
- [/] [plan-delivery] A reverted landing can substitute for a historical sent-back handoff
  - P2, completion pass at `e0c8ec054`, `scripts/overnight/replay/mechanics/replay.py:1106-1125`
  - Recommendation: Refuse reverted case members before judging, require an authoritative rejected handoff for the negative sample, and add a regression with the reverted member labelled reject.
- [/] [plan-delivery] Batch correction discards new sibling rejections
  - P2, completion pass at `e0c8ec054`, `scripts/overnight/integrate.py:1590-1600`
  - Recommendation: Persist every member's verdict from the reconstructed correction batch together, retaining replay provenance. Add a regression where the rejection moves between members and verify that admission remains blocked.
- [/] [plan-delivery] Interrupted correction replay can silently erase a disagreement
  - P2, completion pass at `ea713912f`, `scripts/overnight/integrate.py:1600-1605`
  - Recommendation: Construct all batch observations first and publish them through one atomic write_ledger() replacement. Add an interruption regression proving recovery sees either the original disagreement or the complete correction.
- [/] [plan-delivery] Multiple rejected siblings trigger duplicate correction reads
  - P2, completion pass at `ea713912f`, `scripts/overnight/integrate.py:5514-5515`
  - Recommendation: Deduplicate correction candidates by decision base and ordered member IDs and heads before execution. Test two rejected siblings with one retry marker and assert one judge call and one complete set of persisted verdicts.
- [/] Interrupted shadow batches can conceal a rejection and authorize promotion
  - P2, completion pass at `0b36976d3`, `scripts/overnight/integrate.py:1517-1522`
  - Recommendation: Construct all green shadow observations together and persist them through the existing record_many() method. Add a regression covering an interrupted ordinary shadow batch with a fitting first member and rejected second member, asserting that no partial ledger can pass admission.
- [/] [plan-delivery] Replay can approve evidence against an unrelated checkout
  - P2, completion pass at `21efcc262`, `scripts/overnight/replay/mechanics/replay.py:967-974`
  - Recommendation: Require the published main ref for replay validation and refuse qualification when it cannot be resolved. Add a regression with missing origin/main and a checkout retaining a reverted landing.
- [/] [record] Q152 documents a rollback that the daemon automatically reverses
  - P2, completion pass at `21efcc262`, `todo/answers.md:1142`
  - Recommendation: Document stopping the integrator or removing the approved integration-read pair as the persistent rollback, including how outstanding landing attempts are settled.
- [/] Unpinned replay reports activation without enabling integration-read
  - P2, completion pass at `1738a708d`, `scripts/overnight/replay/mechanics/replay.py:1268-1288`
  - Recommendation: Require `--provider` when recording a routed use, or explicitly report the effective activation state after settlement. Add a regression covering an unpinned integration-read recording with no approved pairs.
- [/] Q152 rollback can interrupt an unfinished landing or leave live admission enabled
  - P2, completion pass at `1738a708d`, `todo/answers.md:1142`
  - Recommendation: Document withdrawal of every approved integration-read pair, allow outstanding journals to reach terminal disposition, verify idle state, then stop the daemon and clear any remaining lease. Describe journal recovery if SIGTERM interrupts an active step.
- [/] Malformed replay cases leave earlier activation intact
  - P2, completion pass at `e74cfcdcb`, `scripts/overnight/replay/mechanics/replay.py:917-922`
  - Recommendation: Validate case, member and expected-verdict types before accessing them. Return a failed replay result through the normal settlement path and test withdrawal of an existing approval on malformed input.
- [/] Q152 incorrectly guarantees recovery in one step
  - P2, completion pass at `e74cfcdcb`, `todo/answers.md:1142`
  - Recommendation: Require repeated step execution until the journal is retired and outstanding dispositions are settled. Document handling of held journals and verify shadow mode before declaring rollback complete.
- [/] Matching judge and main rejections incorrectly block switchover
  - P2, completion pass at `342cd7033`, `scripts/overnight/integrate.py:2718-2722`
  - Recommendation: Compare the effective combined integration decision against main while retaining the mechanical verdict separately. Add a regression with ten qualifying landings and a mechanically green handoff that both the judge and main reject, and verify that a judge fit against a main rejection still blocks admission.
- [/] A judge fit against main rejection permanently blocks promotion
  - P2, completion pass at `1251799d7`, `scripts/overnight/integrate.py:5518-5537`
  - Recommendation: Schedule correction replay for mechanically green fit-against-rejection disagreements using the original batch and decision base. Require a fresh read, retain the original observation and enforce three subsequent fitting landings. Add a regression covering this direction through _step().
- [/] Red correction batches can retry indefinitely without consuming the retry budget
  - P2, completion pass at `d4098a816`, `scripts/overnight/integrate.py:1627-1630`
  - Recommendation: Record an inconclusive correction attempt against the requested handoff whenever failure isolation leaves its required read unresolved. Test consecutive steps with a reproducible sibling failure and an interaction-only failure, verifying cooldown and exhaustion.
- [/] Historical replay reconstructs a different operation from the integrator
  - P2, completion pass at `d4098a816`, `scripts/overnight/replay/mechanics/replay.py:850-872`
  - Recommendation: Reconstruct each authoritative handoff commit in the same order and with the same parent-relative semantics as pick(). Add a multi-commit rename-and-rewrite regression with an independent main edit and compare the reconstructed tree against the actual shadow assembly.
- [/] The performance pass is owed on the squashed history of section 9 (dispatched at `92ff5a5133` before rebasing onto `origin/main` past the pass ceiling)
- [/] The completion pass is owed on the squashed history of section 9 (dispatched at `d4098a816f` before rebasing onto `origin/main` past the pass ceiling)

> **Deferred:** Removed with the lane system (operator 2026-12-16, Q160): main builds everything and the code these items name is gone; revivable from git history -> XREF: 00-infrastructure/TODO-11-lanes-and-integration.md §61 (item: "The lane code goes: `lanes.py`, `lane_bus.py`, `lane.sh`, `lane-desktop.sh`, `lane_registry.py`, `lane5/`, `mechanics/`, the lane map and registry, their hooks, tests, prompts and docs")

---
