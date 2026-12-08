# Track: hosts, integrator and mechanics (weekend of 2026-12-12)

The operator's working order for the weekend of 2026-12-12 (direction of 2026-12-08): set up the two worker hosts, move the lanes to them, finish the integrator and run its trial and rollout, then finish smart mechanics. Every row is a section of the main [implementation plan](../implementation-plan.md) and lives in its own TODO file; this file only orders them. The boxes, titles, Needs and Items are written by `python3 scripts/todo-plan.py --sync` from the sections themselves, exactly as the main plan's are, and `--check` (lint Check 37) refuses a track that has drifted, so the two never disagree. Edit the order and the text between tables by hand; never tick a box here.

## 1. The worker hosts

Install and provision `bosun-srv` and `conclave-srv`, with zram on both ([the plan](../../docs/specs/2026-12-08-bosun-pc-offload-design.md)).

| Done | Section      | Deliverable                                                      | Needs    | Items |
| :--: | ------------ | ---------------------------------------------------------------- | -------- | ----: |
| [ ]  | `D00 T14 §1` | bosun-srv: Ubuntu Server install and tailnet join                | operator |     5 |
| [ ]  | `D00 T14 §2` | bosun-srv: provisioning, zram and the toolchain                  | none     |     7 |
| [ ]  | `D00 T14 §3` | conclave-srv: zram, toolchain and a memory fence around Conclave | operator |     4 |

## 2. The lanes move to their homes

The remote runner and remote lanes, the Azure reference VM for lane 8, then the move itself, measured before and after.

| Done | Section      | Deliverable                                                         | Needs    | Items |
| :--: | ------------ | ------------------------------------------------------------------- | -------- | ----: |
| [ ]  | `D00 T14 §4` | Suites run on a worker host through a remote runner                 | none     |     5 |
| [ ]  | `D00 T14 §5` | Lanes run on a worker host, with the lane bus kept on the main host | none     |     5 |
| [ ]  | `D00 T14 §6` | The Azure Windows 11 reference VM and lane 8's Linux home           | operator |     3 |
| [ ]  | `D00 T14 §7` | The lanes move to their hosts, measured before and after            | none     |     4 |

## 3. The integrator: completion, trial and rollout

The runner hands integration over and the integrator starts with the lanes, its open review follow-ups are closed, then it runs its shadow trial and goes live.

| Done | Section       | Deliverable                                                          | Needs | Items |
| :--: | ------------- | -------------------------------------------------------------------- | ----- | ----: |
| [ ]  | `D00 T11 §21` | The runner hands integration to the integrator                       | none  |     4 |
| [ ]  | `D00 T11 §25` | The integrator names a red batch's culprit and starts with the lanes | none  |     3 |
| [ ]  | `D00 T11 §22` | Section 18's open findings, and the passes that read its last fixes  | none  |    13 |
| [ ]  | `D00 T11 §23` | Section 19's open findings                                           | none  |    22 |
| [ ]  | `D00 T11 §31` | Section 29's open findings                                           | none  |     2 |
| [ ]  | `D00 T11 §32` | Section 30's open findings                                           | none  |     3 |
| [ ]  | `D00 T11 §33` | Section 28's open findings                                           | none  |    11 |
| [ ]  | `D00 T11 §34` | Section 24's open findings                                           | none  |     8 |
| [ ]  | `D00 T11 §35` | Section 24's performance findings                                    | none  |    15 |
| [ ]  | `D00 T14 §8`  | The integrator trial and its rollout                                 | none  |     4 |

## 4. Smart mechanics

The judge uses and their open follow-ups ([TODO-12](../00-infrastructure/TODO-12-smart-mechanics.md)).

| Done | Section       | Deliverable                                                                          | Needs    | Items |
| :--: | ------------- | ------------------------------------------------------------------------------------ | -------- | ----: |
| [ ]  | `D00 T12 §1`  | A repeated finding dispatches a redesign pass                                        | none     |     2 |
| [x]  | `D00 T12 §2`  | Smart mechanics: dispatcher gates and the judge uses                                 | operator |    15 |
| [x]  | `D00 T12 §3`  | The stateless spiral detector and section 2's missing passes                         | none     |     7 |
| [ ]  | `D00 T12 §4`  | Smart mechanics use 4b: the judge pre-reads each worker diff before it is integrated | none     |     4 |
| [x]  | `D00 T12 §6`  | Spiral detector: closing review passes                                               | none     |     3 |
| [ ]  | `D00 T12 §7`  | Spiral detector: heartbeat round and plan passes still owed                          | attended |    13 |
| [ ]  | `D00 T12 §8`  | Each judge use names its key and its providers                                       | none     |     5 |
| [ ]  | `D00 T12 §9`  | The smart exit sorts nit-picking well enough to act                                  | none     |    40 |
| [ ]  | `D00 T12 §10` | Spiral detector threshold: rebase, redesign and legacy stop handling                 | none     |     9 |
