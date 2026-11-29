# Convergent review: the scope shrinks, P3 is fixed without holding the stamp

Operator decision 2026-11-29 (todo/answers.md Q71). Roadmap: [Convergent review](../../todo/00-infrastructure/TODO-08-automation-hardening.md#77-convergent-review-the-scope-shrinks-and-p3-no-longer-holds-the-stamp).

## Why

Measured on `.claude/overnight/reviews/manifest.jsonl` the same day: of 197 reviewed sections the median took 13 passes, 60 took more than 20 and 29 more than 40 ([the lane policy](../../todo/00-infrastructure/TODO-08-automation-hardening.md#48-two-engines-one-gate-set-the-lane-policy): 404). In the long chains the worst finding never falls: the lane policy's chain ends `...222...222...222`. The cause was the review rules, not the code. Every pass reviewed the whole section through six adversarial lenses with fresh eyes, every level blocked, and nothing was ever settled, so a chain ended at the cap rather than when the work was clean. Redesigning a section is sometimes right, but used as the way out of a non-converging review it replaces well-built, well-reviewed code. The spiral detector ([Smart mechanics](../../todo/00-infrastructure/TODO-08-automation-hardening.md#76-smart-mechanics-dispatcher-gates-and-the-judge-uses)) stays as a safeguard against a writer that misbehaves; it is not the mechanism that ends a chain.

Goal: a section outside the kernel and the boot path reaches its stamp in 20 passes or fewer, without weakening the first review.

## Approaches

- A. Prompt only: tell the reviewer the scope. Cheapest, but it depends on the reviewer obeying, and long chains show it drifting.
- B. The dispatcher enforces the scope: it names the fix range, and a finding outside it counts only if it is a P1.
- C. B plus a 20-pass budget outside the kernel and boot paths. **Chosen (operator).** B makes chains converge; the budget makes the target a guarantee and should rarely fire.

## Design

1. **Exhaustive first pass.** The first round and the first performance pass of a section review the whole section and are told to report every finding in that one pass, since later passes review only the fixes.
2. **Settled code.** A later round, performance or reconciliation pass reviews the fix range: `git diff <last reviewed candidate>` with the working tree, each hunk widened by 40 lines for the code it sits in, plus untracked files. Code outside it was reviewed and has not changed: it is settled. A completion is not scoped (it checks delivery and the record, not defects).
3. **What counts.** After a scoped pass `scripts/review_scope.py` recomputes the pass's level from its findings: a finding counts when it is a P1, has no location, touches the fix range, or touches a location the previous pass of the section flagged at a blocking level (so a finding the writer did not fix cannot hide in settled code). The receipt records the counted level as `highest` and the reviewer's own as `declared_highest`; the transcript keeps every finding.
4. **Kernel and boot** (the "deep" effort tier: `src/kernel/`, `include/kernel/`, `src/boot/`): the prompt is scoped the same way, but nothing is filtered, so a P2 anywhere still blocks, and the cap stays 55.
5. **P3 does not hold the stamp** (`blocking = ["P1", "P2"]`). A P3 is fixed in the same fix commit as the blocking findings; the next pass sees the fix in its range.
6. **Budget.** `pass_cap = 20`, `deep_pass_cap = 55`; a section is deep when its changed paths or any of its receipts fall in the deep tier. `closing_cap` (3) and the `Spawned-by` follow-up past it are unchanged. The mechanics endgame (`review_gates.ENDGAME`) becomes the section's cap minus 3.
7. Sections already under review move to these rules from their next pass.

## Non-goals

Fewer lenses, a weaker first round, or a lower reasoning effort. A review that is cheaper per pass is not the aim; one that ends when the work is clean is.

## Left to the builder

The margin (40 lines) and the wording of the prompt text.
