<!-- docs: covers=todo/00-infrastructure/TODO-14-worker-hosts.md sources=scripts/todo-plan.py reviewed=2026-12-08 -->
# Worker Hosts: Where the Lanes Run

The lanes and main used to share one machine. On 2026-12-08 that machine (an i5-11600K with WSL given 6 of its 12 threads) ran at 100% CPU with six lanes, swap full, and one lane section landed in six hours. The answer is more machines, not fewer lanes: [the worker-host roadmap](../../todo/00-infrastructure/TODO-14-worker-hosts.md) moves the lanes to two Ubuntu servers and keeps the main host for main.

## Which lane runs where?

| Host | Runs | Memory |
|---|---|---|
| `bosun-srv` (the Bosun-PC laptop, Ubuntu 24.04 Server) | lanes 1, 2, 3, 4 | 12 GB, zram |
| `conclave-srv` (Ubuntu, also runs Conclave) | helper lanes 5, 6, 7 | 7 GB, zram, lanes fenced to 4.5 GB |
| Azure, beside the Windows 11 reference VM | lane 8 (the Windows 11 parity inventory) | the VM size the operator picks |
| the main host | main: integration, full builds, QEMU boots, pushes | its whole CPU |

A lane holds 0.5 to 1.5 GB between tasks and 2 to 2.5 GB while its suites run (measured per cgroup on 2026-12-08), which is why `bosun-srv` takes four and `conclave-srv`'s helpers are held by their free-memory admission.

## How does a lane on another host stay in step?

The lane bus stays on the main host. A remote lane reaches it over ssh, so claims, leases, locks and handoffs keep their single file-locked implementation, and the lane's branch is pushed to the main host's repository for integration. Every gate is the same on every host; only main pushes to `origin`.

## What is the weekend track?

A track is a hand-ordered list of plan rows in `todo/tracks/`. [The hosts, integrator and mechanics track](../../todo/tracks/2026-12-weekend-hosts-integrator-mechanics.md) orders this file's sections with the integrator's ([TODO-11](../../todo/00-infrastructure/TODO-11-lanes-and-integration.md)) and smart mechanics' ([TODO-12](../../todo/00-infrastructure/TODO-12-smart-mechanics.md)) for the weekend of 2026-12-12. `python3 scripts/todo-plan.py --sync` writes every track row's box, title, Needs and Items from its section, as it does the main plan's, and `--check` (lint Check 37) refuses a track that has drifted or names a section that does not exist. Nothing in a track is ticked by hand.

The full design, the measurements and the reversal steps are in [the worker-host plan](../specs/2026-12-08-bosun-pc-offload-design.md).
