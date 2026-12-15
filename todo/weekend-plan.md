# Worker-Hosts Plan: suites leave the main host (2026-12-16)

The operator's order for moving test load off the main host (direction of 2026-12-08, cut to suites when the lanes went on 2026-12-16, `todo/answers.md` Q160): provision the worker hosts, then run suites on them. Every row is a section of the main [implementation plan](implementation-plan.md) and lives in its own TODO file; this file only orders them. The boxes, titles, Needs and Items are written by `python3 scripts/todo-plan.py --sync` from the sections themselves, exactly as the main plan's are, and `--check` (lint Check 37) refuses a track that has drifted, so the two never disagree. Edit the order and the text between tables by hand; never tick a box here.

**Starts when** the operator says so; until then no row here is worked.

## 1. The worker hosts

Provision `bosun-srv` and `conclave-srv`, with zram on both ([the plan](../docs/specs/2026-12-08-bosun-pc-offload-design.md)).

| Done | Section      | Deliverable                                                      | Needs    | Items |
| :--: | ------------ | ---------------------------------------------------------------- | -------- | ----: |
| [ ]  | `D00 T14 §2` | bosun-srv: provisioning, zram and the toolchain                  | none     |     7 |
| [ ]  | `D00 T14 §3` | conclave-srv: zram, toolchain and a memory fence around Conclave | operator |     3 |

## 2. Suites run on bosun-srv

The remote runner, and the Azure reference VM for the Windows 11 parity inventory.

| Done | Section      | Deliverable                                                              | Needs    | Items |
| :--: | ------------ | ------------------------------------------------------------------------ | -------- | ----: |
| [ ]  | `D00 T14 §4` | Suites run on a worker host through a remote runner                      | none     |     5 |
| [ ]  | `D00 T14 §6` | The Azure Windows 11 reference VM and the inventory capture's Linux home | operator |     3 |

<!-- track: end sha256=c66d9ee9165960cace6ace6eade759d9963526b8e8cc181be291bd4299ec620c -->
