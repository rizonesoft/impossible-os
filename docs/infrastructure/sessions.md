<!-- docs: covers=todo/00-infrastructure/TODO-11-lanes-and-integration.md sources=.conclave/sessions.toml,scripts/watcher/sessions.py,scripts/push_lock.py,scripts/run-desktop.sh reviewed=2026-12-23 -->
# Sessions: What Works Beside the Run

One run builds Impossible OS. It works on `main`, section after section, first through [the focus plan](../../todo/focus-plan.md) and then through [the implementation plan](../../todo/implementation-plan.md). This page lists what else may be open beside it and the one rule they share: every push to `main` goes through the push lock.

## Which sessions are there?

| Session | Works in | Started by |
|---|---|---|
| The run | the primary tree, on `main` | `bash scripts/run.sh start` |
| The watcher | reads the primary tree, never edits it | `bash scripts/watcher/watcher.sh start` |
| Claude, Codex and Agy terminals, by hand | `../impossible-os-terminal-<engine>` each | `bash scripts/run-desktop.sh terminal <claude\|codex\|agy>` |
| The SDK, Brand, Fonts, Icons, Cursors, Wallpapers, Sounds and program sessions | their own repositories | their own launchers |
| The operator's glyph design session, with Claude | `../SDK-glyphs` | the SDK's `scripts/glyph-terminal.sh` |

`bash scripts/run-desktop.sh install` puts a shortcut for the run and for each terminal on the Windows desktop.

## How does the watcher know them?

By name, from `.conclave/sessions.toml`; `python3 scripts/watcher/sessions.py list` prints them. The watcher steers the run and the sibling projects. It reads the hands-on terminals and never types into them.

## Whom does a request for art go to?

Each kind of art has its own repository and Heliograph lane: `impossible/icons`, `impossible/cursors`, `impossible/wallpapers` and `impossible/sounds`. The logo, the identity, the colours and the choice of defaults stay with `impossible/brand`, and interface symbols with `impossible/apps`.

## How is main pushed safely?

Two sessions pushing at once would each rebase onto a tip the other is about to move. So a push runs under one lock:

```bash
python3 scripts/push_lock.py -- bash -c 'git fetch -q origin && git rebase -q origin/main && git push origin HEAD:main'
```

The command holds the lock until it ends, and is stopped with all its processes after an hour, so a stalled push never keeps it. `.githooks/pre-push` refuses a push from a linked worktree that does not hold the lock.

## What happened to the lanes?

From 2026-11-20 to 2026-12-16 extra writers built sections on their own branches and main landed them. The work drifted from `main` while it waited, and landing it cost main more than building it fresh, so the operator removed the system ([the record](../../todo/00-infrastructure/TODO-11-lanes-and-integration.md#61-the-lane-system-is-removed-main-builds-everything)).
