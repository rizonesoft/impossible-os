# Worker-Hosts Plan: lanes 1 to 3 move to bosun-srv (2026-12-14)

The operator's order for moving lane work off the main host (direction of 2026-12-08, reshaped by the three-lane system of 2026-12-14, `todo/answers.md` Q153): provision the worker hosts, run suites and lanes on them, then move worker lanes 1 to 3 to `bosun-srv` and measure. The scripted integrator and the helper lanes are gone ([the three-lane design](../docs/specs/2026-12-14-three-lane-simplification-design.md)), so main lands every handoff by hand and this plan carries no integrator rows. Every row is a section of the main [implementation plan](implementation-plan.md) and lives in its own TODO file; this file only orders them. The boxes, titles, Needs and Items are written by `python3 scripts/todo-plan.py --sync` from the sections themselves, exactly as the main plan's are, and `--check` (lint Check 37) refuses a track that has drifted, so the two never disagree. Edit the order and the text between tables by hand; never tick a box here.

**Starts when** the three-lane system has proven itself: 10 handoffs from lanes 1 to 3 landed by main with nothing lost, no handoff integrating for more than 4 hours, no lane-machinery bug needing a fix in that stretch, and two lanes having run side by side. Until then no row here is worked.

## 1. The worker hosts

Provision `bosun-srv` and `conclave-srv`, with zram on both ([the plan](../docs/specs/2026-12-08-bosun-pc-offload-design.md)).

| Done | Section      | Deliverable                                                      | Needs    | Items |
| :--: | ------------ | ---------------------------------------------------------------- | -------- | ----: |
| [ ]  | `D00 T14 §2` | bosun-srv: provisioning, zram and the toolchain                  | none     |     7 |
| [ ]  | `D00 T14 §3` | conclave-srv: zram, toolchain and a memory fence around Conclave | operator |     4 |

## 2. Lanes 1 to 3 move to bosun-srv

The remote runner and remote lanes, the Azure reference VM for the Windows 11 parity inventory, then the move itself, measured before and after.

| Done | Section      | Deliverable                                                              | Needs    | Items |
| :--: | ------------ | ------------------------------------------------------------------------ | -------- | ----: |
| [ ]  | `D00 T14 §4` | Suites run on a worker host through a remote runner                      | none     |     5 |
| [ ]  | `D00 T14 §5` | Lanes run on a worker host, with the lane bus kept on the main host      | none     |     5 |
| [ ]  | `D00 T14 §6` | The Azure Windows 11 reference VM and the inventory capture's Linux home | operator |     3 |
| [ ]  | `D00 T14 §7` | The lanes move to their hosts, measured before and after                 | none     |     4 |

<!-- track: end sha256=2deb06e932228ba7be79cdca20a51a413371f6cae6a6e1dad839417c05146313 -->
