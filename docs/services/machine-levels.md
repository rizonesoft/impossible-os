<!-- docs: covers=todo/10-platform-services/TODO-14-machine-levels.md sources=scripts/test-smoke-matrix.sh reviewed=2026-12-23 order=14 -->
# The System Fits the Machine

## What is it?

This is the plan for one system that suits a 1 GB board, an old PC, a virtual machine and a new desktop. Impossible OS measures the machine and picks one of three levels: Light, Balanced or Full. A level changes what things cost, such as blur, animations, caches and background work. It never removes a program, a setting or a file type.

## How does it work?

**Today.** There are no levels. The system starts in tests with 512 MB of memory ([`scripts/test-smoke-matrix.sh`](../../scripts/test-smoke-matrix.sh)), and spends the same on every machine.

**Planned.** The first start measures memory, processor, graphics and the system disk. The result chooses the level, never the name of a board or a processor. Heat, a shortage of memory or a low battery lowers the level for a while.

```mermaid
flowchart LR
    M[Measure once] --> L[Level: Light, Balanced, Full]
    H[Heat, memory, battery] --> L
    P[The person's choice] --> L
    L --> S[Effects, caches, background work]
    L --> A[Programs are told]
```

## What are its interfaces?

None exist yet. Planned is a power setting with a GUID of its own. A program asks for it with `RegisterPowerSettingNotification`, as it does for Windows' own power settings, and gets the present level and each change. [Impossible SDK](https://github.com/rizonesoft/ImpossibleSDK) will follow it for its programs.

## How do I use it?

There is nothing to do or to set yet. The plan is a page in Settings that shows the level and the reason, and lets you fix one.

## What is not implemented yet?

Everything on this page is planned.

- [Measure the Machine and Choose Its Level](../../todo/10-platform-services/TODO-14-machine-levels.md#1-measure-the-machine-and-choose-its-level)
- [One Source for the Level, and Word of Each Change](../../todo/10-platform-services/TODO-14-machine-levels.md#2-one-source-for-the-level-and-word-of-each-change)
- [The System's Own Costs Follow the Level](../../todo/10-platform-services/TODO-14-machine-levels.md#3-the-systems-own-costs-follow-the-level)
- [Step Down Under Load, and Back Without Flapping](../../todo/10-platform-services/TODO-14-machine-levels.md#4-step-down-under-load-and-back-without-flapping)
- [The Level in Settings](../../todo/10-platform-services/TODO-14-machine-levels.md#5-the-level-in-settings)
- [The Light Level Proved on a 1 GB PC](../../todo/10-platform-services/TODO-14-machine-levels.md#6-the-light-level-proved-on-a-1-gb-pc)
