# Lane Test Plan: the integrator, so the lanes can be tested (2026-12-12)

The rows lanes 1 to 3 need before they are tested properly: the runner hands integration to the scripted integrator, its open review follow-ups close, the judge pre-reads each worker diff, and the integrator runs its trial and goes live; after the integrator rows, every imported source updates itself (section 44: the SDK and Brand). They are part 3 of [the weekend plan](weekend-plan.md) and one smart-mechanics row; the hosts and the rest of smart mechanics stay there, unpinned. First, new SDK needs never block a commit again (section 43, operator 2026-12-12, Q144); then the temporary lanes 11 to 14 that take the focus plan's independent phases (section 38), then one registry of every lane, 1 to 16, for the integrator and the watcher (section 39). Lane 10, the mechanics lane (`scripts/mechanics/mechanics.sh`, a Claude session beside the run), builds these rows in this order, so the run on main stays on product; it is not a Builds-first track. The operator starts every lane (operator, 2026-12-12). The boxes, titles, Needs and Items are written by `python3 scripts/todo-plan.py --sync`; edit only the order and the prose.

## 1. The integrator and its judge

| Done | Section       | Deliverable                                                                                 | Needs | Items |
| :--: | ------------- | ------------------------------------------------------------------------------------------- | ----- | ----: |
| [x]  | `D00 T11 §47` | Every Codex Session Is Held Like the Others: a Stop Hook and a Heartbeat                    | none  |    13 |
| [x]  | `D00 T11 §43` | New SDK needs never block a commit                                                          | none  |    13 |
| [x]  | `D00 T11 §38` | Temporary lanes 11 to 13 for focus-plan work, with strict pins                              | none  |    34 |
| [x]  | `D00 T11 §39` | Every lane, 1 to 16, is known to the integrator and the watcher                             | none  |    25 |
| [x]  | `D00 T11 §40` | Lane 14 joins the lane system: a Codex writer reviewed by Astra, with the Neon plan look    | none  |    20 |
| [x]  | `D00 T11 §45` | Lane 5's engine is one line of the map: Codex while it has quota, Gemini otherwise          | none  |     5 |
| [x]  | `D00 T11 §46` | A worker builds a row that touches an orchestrator-only file; main lands that file          | none  |    28 |
| [/]  | `D00 T11 §51` | Manual lanes 17 (Claude), 18 (Codex), and 19 (Gemini) for hands-on operator work            | none  |    24 |
| [x]  | `D00 T11 §21` | The runner hands integration to the integrator                                              | none  |    66 |
| [x]  | `D00 T11 §25` | The integrator names a red batch's culprit and starts with the lanes                        | none  |    16 |
| [x]  | `D00 T11 §22` | Receipt binding and worker handoff: transcript, lock and manifest fixes                     | none  |    20 |
| [x]  | `D00 T11 §23` | Integration check scope: path equivalence, stalled checks and guest locks                   | none  |    53 |
| [ ]  | `D00 T14 §8`  | The integrator trial and its rollout                                                        | none  |    11 |
| [x]  | `D00 T14 §9`  | The integrator reads each batch before it lands                                             | none  |     5 |
| [ ]  | `D00 T14 §10` | The integration read goes live after its replay                                             | none  |     5 |
| [ ]  | `D00 T11 §31` | Shadow report: bounded line alignment                                                       | none  |     2 |
| [ ]  | `D00 T11 §32` | Integrator checkout: symbolic targets and Git metadata trust                                | none  |     3 |
| [x]  | `D00 T11 §33` | Live candidates: ambiguous handoff records and stamp cost                                   | none  |    18 |
| [ ]  | `D00 T11 §34` | Scripted integrator: interrupted returns, rollback classing and push target                 | none  |     8 |
| [ ]  | `D00 T11 §35` | Scripted integrator: rollback and polling performance                                       | none  |    15 |
| [ ]  | `D00 T11 §36` | Live candidates: Git read failures and deadline misclassification                           | none  |     2 |
| [ ]  | `D00 T11 §37` | A handoff that changes an item count still carries its review chain                         | none  |     5 |
| [ ]  | `D00 T12 §4`  | Smart mechanics use 4b: the judge pre-reads each worker diff before it is integrated        | none  |     4 |
| [ ]  | `D00 T11 §44` | Every imported source updates itself                                                        | none  |     8 |
| [ ]  | `D00 T11 §55` | A waiting worker blocks on the bus instead of polling with model turns                      | none  |     4 |
| [ ]  | `D00 T11 §56` | Plan tracks are hand-written: no merge, rollback or patch identity treats them as generated | none  |     5 |

<!-- track: end sha256=03093e7a5e032878b476bd205ab7d00a25d6f2d1e34447ceb11eef618a46b585 -->
