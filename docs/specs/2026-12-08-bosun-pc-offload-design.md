# bosun-srv: an Ubuntu Server Worker Host for the Lanes (plan, 2026-12-08)

Operator direction, 2026-12-08: reinstall the Bosun-PC laptop with Ubuntu as `bosun-srv` (hostname set by the operator the same evening, matching `conclave-srv`), and move lane work there so the main host stops running out of CPU. First planned as Ubuntu Desktop; changed the same evening to **Ubuntu Server**, since the laptop's Windows roles move to Azure and nothing needs a screen there: lanes are tmux sessions watched over ssh, and the desktop's RAM and CPU go to lanes instead.

## Why

On 2026-12-08 the main host (an i5-11600K with WSL given 6 of its 12 threads) ran at 100% CPU with six lanes and main: load 28 to 38, swap full, runner-suite timing tests failing and suites hitting their 600 s caps, and one lane section landed in six hours. Measured per cgroup over 20 s: the lanes and main used about 340% of the 600% available, almost all of it in Python test suites; the other site projects (ddev containers, headless Chromium) used about 200%. `conclave-srv` was idle but has 7 GB of RAM. The operator chose to keep WSL at 6 threads and to keep six lanes, so the capacity has to come from a second machine.

## What moves, in order

1. **The runner and pre-push suites** (first, biggest win, smallest change). They are the heaviest Impossible OS load, they need no shared state beyond the commit under test, and a remote failure is still a failure.
2. **Whole worker lanes** (second). A lane is an agy session, a linked worktree and its own test runs; moving one moves all of its CPU. It needs the lane bus reachable from bosun-srv, which today is local files on the main host.
3. **The other site projects** are out of scope here; they belong to their own repositories.

Main, the run, integration, full builds, QEMU boots and pushes stay on the main host. bosun-srv never pushes to origin.

## Phase 0: the laptop (operator, at the machine)

1. Copy anything worth keeping off the Windows install. Reinstalling erases it. The laptop's Windows served the Windows 11 parity inventory captures and WHPX runs; both move to an Azure Windows 11 virtual machine (operator, 2026-12-08), and WHPX also keeps running on the main PC's Windows (`scripts/machines/run-qemu.ps1 -Accel whpx`) meanwhile. See "The Windows roles move to Azure" below.
2. In the firmware setup, enable Intel VT-x (or AMD-V) so `/dev/kvm` exists; set the laptop to power on after AC loss if the option exists.
3. Install **Ubuntu 24.04 LTS Server**, hostname `bosun-srv`, user `bosun`, full-disk install with LVM, and tick "Install OpenSSH server". Use Ethernet for the install if possible: the server installer joins Wi-Fi only when the driver is built in, and Wi-Fi is easier to add afterwards (netplan) with a cable connected. Run any later release upgrade (`do-release-upgrade`) inside tmux and never reboot until it asks: on 2026-12-13 a reboot part way through one left the host with no network and no `sudo`, and it had to be reinstalled.
4. After first boot: `sudo apt update && sudo apt full-upgrade`.
5. Install Tailscale (`curl -fsSL https://tailscale.com/install.sh | sh`, then `sudo tailscale up`); it joins as `bosun-srv`, so the old Windows `bosun-pc` device can simply be removed from the admin console whenever convenient. The main host gets a `bosun-srv` entry in `~/.ssh/config` (HostName `bosun-srv.tail24b926.ts.net`, User `bosun`).
6. Keep it awake with the lid closed: `HandleLidSwitch=ignore` and `HandleLidSwitchExternalPower=ignore` in `/etc/systemd/logind.conf` (the session can do this over ssh once step 7 is done); a server install has no desktop suspend to turn off.
7. From the main host: `ssh-copy-id bosun@bosun-srv.tail24b926.ts.net`, then tell the session it is ready.

## Phase 1: provision (session, over ssh)

- Record the hardware (cores, threads, disk) in this document. RAM is 12 GB (operator upgrade, 2026-12-08, the most the laptop takes). Measured on the main host that day, a lane holds 0.5 to 1.5 GB between tasks and peaks at 2 to 2.5 GB while its suites run (the inventory lane peaked at 4.7 GB), so after about 0.7 GB for the server, bosun-srv takes **4 lanes** safely and 5 with zram enabled; the inventory lane stays on the main host. Enable zram (`zram-tools`) during provisioning.
- Clone the repository to `~/impossible/OS` and run `bash scripts/setup.sh` then `bash scripts/setup.sh --verify`; the bootstrap contract in `docs/infrastructure/development-tooling.md` is the checklist.
- Install `agy` and Codex for the lanes' Astra passes, with the same `~/.codex/config.toml` model pin as the main host. There is no browser on the server: Codex signs in with `codex login --device-auth` (the operator finishes it on any machine); if agy has no headless sign-in, its token is copied from the main host over ssh. Credentials come from the 1Password Conclave vault or that copy, never typed into chat.
- Done when `scripts/setup.sh --verify` passes and `python3 scripts/overnight/tests/run_all.py` runs green on bosun-srv.

## Phase 2: remote test runs

- A new `scripts/remote_run.sh <host> -- <command>` sends the commit under test to bosun-srv (`git push` of a temporary ref to a bare repository there, so only the delta travels), checks it out in a scratch worktree, runs the command, streams its output back and returns its exit status. It honours the repository's deadlines and stops the remote process group on timeout (the "a child process never outlives its test" rule applies across ssh: the remote side runs under `setsid` and is killed as a group).
- `.githooks/pre-push` runs the control-plane suite through it when `IMPOSSIBLE_OS_REMOTE_RUN` names a host and that host answers within 5 s; otherwise it runs locally exactly as today. A remote failure blocks the push like a local one; only an unreachable host falls back.
- Tests: a fake remote (a local bare repository and `ssh` shim) proves the pass, fail, timeout-kills-the-group and unreachable-falls-back paths.
- Done when a control-plane push gates on bosun-srv and the main host's load during that push drops by the suite's share.

## Phase 3: remote worker lanes

- The lane bus stays on the main host and stays the single source of truth. A lane on bosun-srv calls it through `ssh main-host python3 scripts/lane_bus.py ...` (a thin wrapper selected by `IMPOSSIBLE_OS_PRIMARY_HOST`), so claims, leases, locks and handoffs keep their existing atomic, file-locked implementation instead of gaining a network protocol.
- The lane's worktree lives on bosun-srv; its branch is pushed to the main host's repository (a git remote over ssh), where `handoff` and integration read it exactly as they read a local lane branch today.
- `.conclave/lanes.toml` gains a `host` key per lane (absent means local); `lane.sh start lane-N` starts the session on that host over ssh, and the watcher's `check.sh` reads remote panes the same way.
- Tests: the existing lane suites run with a fake remote host (an `ssh` shim that runs locally under a separate `HOME`), covering claim, expand-lease, handoff and the landed reset across the boundary.
- Done when one lane runs on bosun-srv, hands off a section, and main lands it, with that lane's CPU gone from the main host.

## Where each lane runs (operator, 2026-12-08)

| Host | Lanes | Why it fits |
|---|---|---|
| `bosun-srv` (12 GB, zram) | 1, 2, 3, 4 | four ordinary lanes at 2 to 2.5 GB peak each, about 9 to 10 GB of the 11 GB free |
| `conclave-srv` (7 GB, zram) | 5, 6, 7 (helpers) | helpers claim only while the host has `min_free_gib` (3) free, so a third one waits instead of starving Conclave's services; lane-7 (docs) is light |
| Azure, beside the Windows 11 VM | 8 (Windows 11 parity inventory) | the inventory lane works against the Windows reference; the lane itself needs Linux (a small Azure Linux VM, or WSL2 inside the Windows VM on a nested-virtualization size) |
| main host | main | builds, tests and the boot matrix get the whole CPU |

Lane 4's own pile is kernel follow-ups; it ran inventory captures on 2026-12-08 only because lane 8 was off and helpers borrow other piles. The `host` key in `.conclave/lanes.toml` records this table once phase 3 lands, and `conclave-srv`'s Conclave services are watched after its lanes start (a judge timeout there means its lanes are starving it).

## Phase 4: measure and settle

- Re-measure the main host per cgroup with the same 20 s sample and record the before and after here.
- Decide from that measurement how many lanes run on each host, and record it in `todo/answers.md`.

## The Windows roles move to Azure

The operator will create an Azure Windows 11 virtual machine for the jobs the laptop's Windows did, the inventory first:

- **Inventory reference.** The Windows 11 parity inventory ([TODO-17](../../todo/08-graphics-ui/TODO-17-win11-parity-inventory.md)) captures every shell element from a pinned Windows 11 build; the Azure VM becomes that pinned reference machine. Pin its image version and record it in the inventory, so captures stay comparable.
- **WHPX.** Running QEMU with WHPX inside the VM needs nested virtualization, which Azure offers only on some sizes (the Dv3/Ev3 generations and later); pick one of those if WHPX runs there.
- **Licensing and cost** are the operator's: Windows 11 images on Azure need eligible licensing (multitenant hosting rights through a Microsoft 365 or Windows Enterprise subscription), and the VM bills while it runs, so it is stopped between capture sessions.

## What it does not change

The gates. Every lane commit still passes the same hooks, every section the same Astra passes, and main still runs the full build, tests and boot matrix before it pushes. bosun-srv adds capacity; it does not add a second integrator or a second push path.

## Reversal

Phase 2 is one environment variable: unset `IMPOSSIBLE_OS_REMOTE_RUN` and every suite runs locally. Phase 3 is one `host` key per lane: remove it and the lane starts locally again. The laptop itself can be reinstalled with Windows from Microsoft's media; that is the only step that is not reversible in software.
