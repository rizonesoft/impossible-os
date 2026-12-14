---
schema_version: 1
id: worker-hosts
domain: 00-infrastructure
status: active
title: "TODO-14 -- Worker Hosts"
---

# TODO-14 -- Worker Hosts

> **Goal:** Lane work runs on two more Ubuntu machines so the main host keeps its CPU for main's builds, tests and boot matrix: `bosun-srv` (the Bosun-PC laptop, 12 GB) takes lanes 1 to 4, `conclave-srv` (7 GB) takes helper lanes 5 to 7, and lane 8 (the Windows 11 parity inventory) runs on Azure beside the Windows 11 reference VM. Design and measurements: [the worker-host plan](../../docs/specs/2026-12-08-bosun-pc-offload-design.md). The weekend order across this file, the integrator and smart mechanics is [the weekend plan](../weekend-plan.md).

## Inputs

- [docs/specs/2026-12-08-bosun-pc-offload-design.md](../../docs/specs/2026-12-08-bosun-pc-offload-design.md) -- the plan, the lane split and the 2026-12-08 load measurements
- [TODO-11-lanes-and-integration.md](TODO-11-lanes-and-integration.md) -- the lane bus, leases and the integrator these hosts plug into
- [docs/infrastructure/development-tooling.md](../../docs/infrastructure/development-tooling.md) -- the host bootstrap contract (`scripts/setup.sh`)

## Implementation Order

| ⭐  | Order | Section | Deliverable                                                         | Depends On                   | Status |
| --- | :---: | :-----: | ------------------------------------------------------------------- | ---------------------------- | :----: |
| ⭐  |   1   |   §1    | bosun-srv: Ubuntu Server install and tailnet join                   | none                         |  [x]   |
| ⭐  |   2   |   §2    | bosun-srv: provisioning, zram and the toolchain                     | §1                           |  [ ]   |
| ⭐  |   3   |   §3    | conclave-srv: zram, toolchain and a memory fence around Conclave    | none                         |  [ ]   |
| ⭐  |   4   |   §4    | Suites run on a worker host through a remote runner                 | §2                           |  [ ]   |
| ⭐  |   5   |   §5    | Lanes run on a worker host, with the lane bus kept on the main host | §2, §3                       |  [ ]   |
| ⭐  |   6   |   §6    | The Azure Windows 11 reference VM and lane 8's Linux home           | none                         |  [ ]   |
| ⭐  |   7   |   §7    | The lanes move to their hosts, measured before and after            | §4, §5, §6                   |  [ ]   |
| ⭐  |   8   |   §8    | The integrator trial and its rollout                                | §7, TODO-11 §21, TODO-11 §25 |  [ ]   |
| ⭐  |   9   |   §9    | The integrator reads each batch before it lands                     | §8                           |  [ ]   |
| ⭐  |  10   |   §10   | The integration read goes live after its replay                     | §9                           |  [ ]   |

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

> **Spawned-by:** root

**Needs:** operator

> **User impact:** helper lanes on the Conclave host must never starve the judge and services the runner relies on.

The same provisioning as section 2, plus a limit that keeps lanes off Conclave's memory. The operator grants sudo for the `venom` user (or types the password at the step).

- [ ] `scripts/hosts/provision.sh conclave-srv` runs: zram on, toolchain verified, agy and Codex signed in
- [ ] Lanes run in a systemd slice (`impossible-lanes.slice`) with `MemoryHigh=4G` and `MemoryMax=4.5G`, so Conclave's services keep their memory
- [ ] The helpers' admission (`[helpers] min_free_gib`) is read on this host, so a third helper waits instead of claiming
- [ ] A check reads Conclave's health (its services running and the judge answering) before and after lanes start, and the watcher digest reports it

## 4. Suites run on a worker host through a remote runner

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

- [ ] `.conclave/lanes.toml` takes a `host` key per lane; absent means local
- [ ] A remote lane calls the bus through `ssh <main host> python3 scripts/lane_bus.py ...` (`IMPOSSIBLE_OS_PRIMARY_HOST`), so claims, leases and handoffs keep their file-locked implementation
- [ ] The lane's worktree lives on its host and its branch is pushed to the main host's repository, where handoff and integration read it as they read a local branch
- [ ] `lane.sh start|stop lane-N` acts on the lane's host over ssh, and the watcher's `check.sh` reads remote panes
- [ ] The lane suites run with a fake remote host (an `ssh` shim under a separate `HOME`) through claim, expand-lease, handoff and the landed reset

## 6. The Azure Windows 11 reference VM and lane 8's Linux home

> **Spawned-by:** root

**Needs:** operator

> **User impact:** the Windows 11 parity inventory needs a pinned Windows reference, and the laptop that held one is becoming bosun-srv.

The VM bills while it runs and needs eligible Windows 11 licensing, so the operator creates it and stops it between capture sessions.

- [ ] The operator creates the Windows 11 VM on a nested-virtualization size (Dv3 or Ev3 and later); its image version is recorded in the inventory
- [ ] Lane 8's Linux home is chosen and recorded: a small Azure Linux VM beside it, or WSL2 inside it
- [ ] The inventory capture scripts reach the VM from lane 8's home, and one capture runs end to end

## 7. The lanes move to their hosts, measured before and after

> **Spawned-by:** root
> **User impact:** the move is the point of this file: main's host gets its CPU back and lanes stop timing out under load.

- [ ] The main host is measured first (per-cgroup CPU over 20 s, load, swap, as on 2026-12-08)
- [ ] Lanes 1 to 4 run on bosun-srv, 5 to 7 on conclave-srv, 8 on Azure; `host` keys set in `.conclave/lanes.toml`
- [ ] Each moved lane claims, hands off and lands one section through main
- [ ] The main host is measured again; the before and after go in the plan and in `todo/answers.md` with the final lane counts

## 8. The integrator trial and its rollout

> **Spawned-by:** root
> **User impact:** today main lands every handoff by hand at its own boundaries, so finished lane work waits until main is steered.

The integrator is built ([live batches](TODO-11-lanes-and-integration.md#24-the-scripted-integrator-lands-live-batches)) but has never run: its shadow record reads 0 of 10. This section runs the trial and the switch, once the runner hands it integration ([§21](TODO-11-lanes-and-integration.md#21-the-runner-hands-integration-to-the-integrator)) and it starts with the lanes ([§25](TODO-11-lanes-and-integration.md#25-the-integrator-names-a-red-batchs-culprit-and-starts-with-the-lanes)).

- [ ] The integrator runs in shadow beside the lanes until `integrate.py report` shows the record passing (10 counted cycles, no disagreement)
- [ ] It goes live and lands its first five batches with main not integrating them; each is checked against what main would have landed
- [x] A red batch is caught and its culprit named once, on a real or a staged handoff (verified on a staged 2-member batch in `test_section8_integrator_rollout.py`)
- [ ] The rollout is recorded in `todo/answers.md`, and main's own integration step is left only for `route: main` handoffs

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

## 9. The integrator reads each batch before it lands

> **Spawned-by:** root
> **User impact:** today main reads every handoff's diff before landing it and sends back what does not fit; the integrator runs only the mechanical gates, so a handoff that passes every test but fits main badly would land unread.

Operator decision 2026-12-14: the integrator gets the integration read that main does today, through the Conclave judge (provider routing per use, Claude Code as the fallback), so main can leave integration without lowering the bar. It is an integration check, not a review: Astra stays the only reviewer of a section's own correctness, and the read asks only whether the batch fits main.

- [ ] A judge use `integration-read` returns fit or reject, with evidence, for each handoff in a batch
  - It checks conflicts with other sections or main, drift from a cited design spec, scope outside the section, and changed shared contracts (ABI, lane map, plan, orchestrator-only files)
- [ ] Kernel and boot handoffs (`DEEP_PATHS`) get the deeper read; one judge call per batch
- [ ] A reject goes back through `integrate-reject` at stage `integration-read`, so the lane gets an ordinary fix request
- [ ] The read ships report-only: it records what it would have rejected beside each batch, and rejects nothing
- [ ] Its spend counts against the judge's daily cap; a judge failure lands the batch on the mechanical gates alone

## 10. The integration read goes live after its replay

> **Spawned-by:** root
> **User impact:** until this lands, the integration read only reports; this section is the switchover, kept separate so it is not forgotten once section 9 ships.

Operator decision 2026-12-14: prove the read before it acts, and make the switchover its own section. The read runs report-only beside section 8's shadow on the same handoffs, and turns on with the integrator's own switchover.

- [ ] Build the replay set: past handoffs main sent back or reverted, from the lane bus history, each with its known answer
- [ ] Run `integration-read` over the replay set and record the result in `.conclave/mechanics.json`
- [ ] Compare its report-only verdicts on the shadow handoffs with main's own reads, and record agreement and misses in `todo/answers.md`
- [ ] Switch the read to acting (rejects become fix requests) once the replay passes, recorded with what reversing it costs
- [ ] Main stops its own diff read for integrator-landed batches, keeping it only for `route: main` handoffs
