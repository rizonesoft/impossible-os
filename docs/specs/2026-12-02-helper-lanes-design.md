# Helper Lanes: Optional Lanes 4 to 8 (design, 2026-12-02)

Operator direction, 2026-12-02: two (then five) more lanes, optional, each with a specific job first and general work after, started only when tokens allow. Lanes 1 to 3 stay the roadmap builders and the normal configuration.

## What a helper lane is

A helper lane (`helper = true` in `.conclave/lanes.toml`) never claims a row the way lanes 1 to 3 do. It works a **pile**: a filter over the claimable sections that belong to its specialty, and those sections are removed from what lanes 1 to 3 can claim. It also answers **assist** requests: a main lane asks over the bus for help with part of its current section, and a live helper takes that part. When its own pile is empty it takes from the other helpers' piles (general), never from the plan's ordinary rows; when every pile is empty it waits.

Any helper runs without any other helper. Each is started by hand (`lane.sh start lane-N`, or its desktop shortcut); `lane.sh start all` starts only main and lanes 1 to 3.

| Lane | Pile (first job) |
|---|---|
| lane-4 | Kernel upkeep: follow-up sections (`**Spawned-by:**`) in `01-boot-platform`, `02-kernel-core`, `03-memory-concurrency`; assists for kernel sections |
| lane-5 | Review debt: every other follow-up section (`**Spawned-by:**`), product domains before `00-infrastructure` |
| lane-6 | Drivers and storage upkeep: follow-up sections in `04-drivers-hardware`, `05-storage-filesystems`; assists for those sections |
| lane-7 | Docs and site: the documentation-site TODO (`00-infrastructure/TODO-10-documentation-site.md`); doc-freshness warnings become its work once they are filed there |
| lane-8 | Win11 parity inventory: `08-graphics-ui/TODO-17-win11-parity-inventory.md`, which is line items in the roadmap |

A pile whose lane is not live is not reserved: its sections return to lanes 1 to 3, so nothing waits on a lane that is switched off.

## Admission

A helper claims only while the system can absorb it: main's queue of handoffs waiting to land is at most `max_queue` (3) and the host's available memory is at least `min_free_gib` (3 GiB), both in a `[helpers]` table of the lane map. Otherwise claim-next answers `waiting-for-admission` and the lane waits. The watcher reports admission refusals and stops a helper that has waited a whole day.

## Assist (second step, not built in the first)

`lane_bus.py assist <lane> --paths <paths> --summary <what>` by a main lane posts an assist request for part of its current claim (paths inside its lease). A live helper's claim-next takes an open request before its pile: it gets a sub-lease of those paths, works on the main lane's branch base, and hands off as a normal handoff that names the parent claim. The parent lane does not touch the assisted paths until the assist lands.

## Icons and numbering

Lanes 4 to 8 get desktop shortcuts with the top-right number pill lanes 1 to 3 carry, and, bottom right, the helper's job mark in place of the Gemini mark: a chip (kernel), a ticked clipboard (review debt), a disk drum (drivers and storage), a page (docs) and a window (inventory). The watcher's radar badge carries a 9.

## Reversal

Remove the `[lane.lane-4]` to `[lane.lane-8]` tables and the `[helpers]` table: lanes 1 to 3 then claim the pile sections again and nothing else changes.
