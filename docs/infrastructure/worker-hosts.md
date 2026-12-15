<!-- docs: covers=todo/00-infrastructure/TODO-14-worker-hosts.md sources=scripts/todo-plan.py reviewed=2026-12-16 -->
# Worker Hosts: Suites Off the Main Host

Every suite, build and boot runs on one machine today. On 2026-12-08 that machine (an i5-11600K with WSL given 6 of its 12 threads) ran at 100% CPU with its swap full. [The worker-host roadmap](../../todo/00-infrastructure/TODO-14-worker-hosts.md) moves test suites to two Ubuntu servers and keeps the main host for the run's builds, QEMU boots and pushes. It was first drawn for the lane system; that went on 2026-12-16, and the two sections that moved lanes are closed.

## What runs where?

| Host | Runs | Memory |
|---|---|---|
| `bosun-srv` (the Bosun-PC laptop, Ubuntu 26.04 Server) | test suites | 12 GB, zram |
| `conclave-srv` (Ubuntu, also runs Conclave) | test suites, fenced to 4.5 GB | 7 GB, zram |
| Azure | the Windows 11 reference VM for the parity inventory | the VM size the operator picks |
| the main host | the run: building, QEMU boots, pushes | its whole CPU |

Only `bosun-srv`'s operating system is installed so far; nothing runs on a worker host yet.

## What is the worker-hosts plan?

A track is a hand-ordered list of plan rows kept beside the plan as `todo/<name>-plan.md`. [The worker-hosts plan](../../todo/weekend-plan.md) orders this file's sections. `python3 scripts/todo-plan.py --sync` writes every track row's box, title, Needs and Items from its section, as it does the main plan's, and `--check` (lint Check 37) refuses a track that has drifted or names a section that does not exist. Nothing in a track is ticked by hand.

The full design, the measurements and the reversal steps are in [the worker-host plan](../specs/2026-12-08-bosun-pc-offload-design.md).
