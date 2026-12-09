#!/usr/bin/env python3
"""Verdict for the double-panic smoke legs (SMOKE_CRASH_TEST=double-*).

Two CPUs panic in one boot (crash_test=4, 5 or 6: an NMI makes an AP raise
KeBugCheckExFrame(0xE2) while the BSP panics with code 0xDEAD), then the guest
is warm-reset and the next boot reports the cross-boot evidence record. This
reads the ANSI-stripped serial log of both boots and fails unless every
acknowledgment is there and agrees:

  * the fixture named the AP it sent the NMI to, and no ordering timeout;
  * exactly two panic reports, each a whole block ending in its own
    "  on CPU apic=0x.." line, from two different CPUs, one of them that AP;
  * exactly one whole "secondary panic ... parked" line, naming one of them
    as parked and the other (by logical id: the AP's from the fixture line,
    the BSP's 0) as the owner;
  * exactly one stop screen, whose stop code is the WINNER's bugcheck;
  * the crash dump landed;
  * the next boot found the record, and its STOP is the winner's code;
  * the next boot replayed the crashed boot's log, the fixture's line in it.

The mode fixes which CPU must win: "ap" (crash_test=5) the AP, "split"
(crash_test=6, the AP owns the evidence page first and is held before its
owner claim) the BSP, "race" (crash_test=4) either, as long as every line
agrees on which.

    python3 scripts/smoke-double-panic.py check <stripped-serial-log> <race|ap|split>

    python3 scripts/smoke-double-panic.py first-boot <stripped-serial-log>

prints what the first boot said itself (its replayed lines and every later
boot left out), so a crash leg's kernel checks read the boot that crashed.

    python3 scripts/smoke-double-panic.py check-replay <stripped-serial-log> <last line>

judges the lone crash of crash_test=7: the first boot logged the fixture and
reached its last line, and the very next boot replayed that log, once, and
found the record. A third boot (the fixture crashes every boot) counts for
nothing.

    python3 scripts/smoke-double-panic.py check-cut <stripped-serial-log> <last line>

judges crash_test=8 (the split crash, reset where its log save begins): both
CPUs reported, the first boot reached its last line, and the next boot found
one record, the winner's (the BSP), and no log of the crashed boot.

    python3 scripts/smoke-double-panic.py wait <serial-log> <seconds> <qemu-pid>

waits until the second boot has reported its whole record, reached the
prompt, crashed, failed or ended, or QEMU is gone, so that a verdict can be
given; fails when none of these happened in time.

Prints "STOP_NAME=<name>" (the stop code the screen must show) and a summary
on success; prints the reason and exits 1 otherwise.
"""
from __future__ import annotations

import pathlib
import re
import sys
import time
from collections.abc import Callable
from typing import NamedTuple

MODES = {"race": 4, "ap": 5, "split": 6}
LOADER_ENTRY = "efi_main entered"
AP_STOP = ("MANUALLY_INITIATED_CRASH", 0xE2)
BSP_STOP = ("KERNEL_PANIC", 0xDEAD)

ORDER_RE = re.compile(r"crash_test=(\d+) -- NMI to CPU (\d+) \(apic (\d+)\), then a BSOD here")
ON_CPU_RE = re.compile(r"^  on CPU apic=0x([0-9A-F]+)$")
PARK_RE = re.compile(r"^\[PANIC\] secondary panic on CPU apic=0x([0-9A-F]+) parked; "
                     r"logical CPU 0x([0-9A-F]+) owns the crash$")
STOP_RE = re.compile(r"^\s*Stop code:\s+(\S+)\s*$")
RECORD_RE = re.compile(r"Previous crash evidence found \(STOP 0x([0-9a-f]+) rip=0x[0-9a-f]+\)")
DUMP = r"Crash dump saved to C:\Impossible\System\crashdump.log"
FORBIDDEN = ("never reached the ordering point", "needs a second online CPU")
# A report's header, then at most the "  at <file>" line, then its CPU line.
REPORT_SPAN = 3
REPLAY = "[CRASH-PREV] "


class VerdictError(Exception):
    pass


class Boot(NamedTuple):
    live: list[str]         # what this boot says itself
    replayed: list[str]     # what it repeats of the log of the boot before


def split_boots(text: str) -> list[Boot]:
    """The log's lines, one Boot per loader entry (lines before the first dropped)."""
    boots: list[Boot] = []
    for line in text.split("\n"):       # a serial line ends at LF; splitlines() ends it at more
        replay = line.startswith(REPLAY)
        if LOADER_ENTRY in line and not replay:
            boots.append(Boot([], []))
        if boots:
            (boots[-1].replayed if replay else boots[-1].live).append(line)
    return boots


def first_boot(text: str) -> str:
    """The live lines of the log's first boot: what the boot that crashed said itself."""
    boots = split_boots(text)
    if not boots:
        raise VerdictError("the log holds no loader entry (%r)" % LOADER_ENTRY)
    return "\n".join(boots[0].live) + "\n"


def crash_and_next(text: str) -> tuple[list[str], Boot]:
    """The live lines of the crash boot, and the boot after it."""
    boots = split_boots(text)
    if len(boots) < 2:
        raise VerdictError("expected the crash boot and the boot after the reset, saw %d" % len(boots))
    return boots[0].live, boots[1]


def records(lines: list[str]) -> list[int]:
    return [int(m.group(1), 16) for m in (RECORD_RE.search(x) for x in lines) if m]


def reports(lines: list[str]) -> list[int]:
    """APIC id of every panic report, in order. A report whose CPU line is
    missing or not whole (another CPU's bytes braided into it) is an error."""
    found = []
    for i, line in enumerate(lines):
        if not line.startswith("[PANIC] ") or PARK_RE.match(line):
            continue
        for follow in lines[i + 1:i + 1 + REPORT_SPAN]:
            m = ON_CPU_RE.match(follow)
            if m:
                found.append(int(m.group(1), 16))
                break
        else:
            raise VerdictError("panic report %r has no whole CPU line after it" % line[:60])
    return found


def check(text: str, mode: str) -> tuple[str, str]:
    if mode not in MODES:
        raise VerdictError("mode must be one of %s" % ", ".join(MODES))
    first, second = crash_and_next(text)
    body = "\n".join(first)

    for bad in FORBIDDEN:
        if bad in body:
            raise VerdictError("fixture: %s" % bad)
    orders = [m for m in (ORDER_RE.search(x) for x in first) if m]
    if len(orders) != 1:
        raise VerdictError("expected one fixture NMI line, saw %d" % len(orders))
    if int(orders[0].group(1)) != MODES[mode]:
        raise VerdictError("fixture ran crash_test=%s, mode %s needs %d"
                           % (orders[0].group(1), mode, MODES[mode]))
    ap = int(orders[0].group(3))
    ap_logical = int(orders[0].group(2))

    cpus = reports(first)
    if len(cpus) != 2 or len(set(cpus)) != 2:
        raise VerdictError("expected one panic report from each of two CPUs, saw apic %s"
                           % (cpus or "none"))
    if ap not in cpus:
        raise VerdictError("no panic report from the NMI'd AP (apic %d); reports from %s" % (ap, cpus))

    parks = [m for m in (PARK_RE.match(x) for x in first) if m]
    if len(parks) != 1:
        raise VerdictError("expected one whole secondary-panic park line, saw %d" % len(parks))
    loser = int(parks[0].group(1), 16)
    if loser not in cpus:
        raise VerdictError("the parked CPU (apic %d) never reported a panic" % loser)
    winner = cpus[0] if cpus[1] == loser else cpus[1]
    # The park line names the owner by LOGICAL id; the fixture's order line maps
    # the AP's, and the BSP is logical CPU 0. It must name the winner.
    owner_logical = int(parks[0].group(2), 16)
    expected_owner = ap_logical if winner == ap else 0
    if owner_logical != expected_owner:
        raise VerdictError("the park line says logical CPU %d owns the crash, the winner (apic %d) is "
                           "logical CPU %d" % (owner_logical, winner, expected_owner))
    if mode == "ap" and winner != ap:
        raise VerdictError("mode ap: the AP (apic %d) must win, apic %d did" % (ap, winner))
    if mode == "split" and loser != ap:
        raise VerdictError("mode split: the AP (apic %d) must park, apic %d did" % (ap, loser))
    name, code = AP_STOP if winner == ap else BSP_STOP

    stops = [m.group(1) for m in (STOP_RE.match(x) for x in first) if m]
    if stops != [name]:
        raise VerdictError("expected one stop screen showing %s, saw %s" % (name, stops or "none"))
    if DUMP not in body:
        raise VerdictError("the crash dump never landed")

    found = records(second.live)
    if len(found) != 1:
        raise VerdictError("the boot after the reset reported %d crash record(s), expected 1"
                           % len(found))
    got = found[0]
    if got != code:
        raise VerdictError("the record names STOP 0x%x, the winner (apic %d) was 0x%x"
                           % (got, winner, code))
    replayed = [m.group(0) for m in (ORDER_RE.search(x) for x in second.replayed) if m]
    if replayed != [orders[0].group(0)]:
        raise VerdictError("the boot after the reset did not replay the crashed boot's log "
                           "(its fixture line came back %d times)" % len(replayed))
    return name, ("winner apic %d (%s), loser apic %d parked, record STOP 0x%x on the next boot"
                  % (winner, name, loser, got))


# Past where a boot reports its record: the prompt, its own crash, or a boot that failed.
END_RE = re.compile(r"Boot complete|crash_test=\d+ -- |\[CRIT\] BOOT FATAL|\[BOOT HALT\]")
LONE_RE = re.compile(r"crash_test=7 -- triggering deliberate BSOD")


def check_replay(text: str, last: str) -> str:
    first, second = crash_and_next(text)
    if sum(1 for x in first if LONE_RE.search(x)) != 1:
        raise VerdictError("the crash boot did not log its fixture once")
    if not any(last in x for x in first):
        raise VerdictError("the crash boot never reached %r" % last)
    if DUMP in "\n".join(first):
        raise VerdictError("the crash boot saved a dump it was to do without")
    replayed = sum(1 for x in second.replayed if LONE_RE.search(x))
    if replayed != 1:
        raise VerdictError("the boot after the reset did not replay the crashed boot's log "
                           "(its fixture line came back %d times)" % replayed)
    found = records(second.live)
    if found != [BSP_STOP[1]]:
        raise VerdictError("the boot after the reset found records %s" % [hex(x) for x in found])
    return "the panic ended at %r and the next boot replayed its log" % last


def check_cut(text: str, last: str) -> str:
    first, second = crash_and_next(text)
    body = "\n".join(first)
    for bad in FORBIDDEN:
        if bad in body:
            raise VerdictError("fixture: %s" % bad)
    if [m.group(1) for m in (ORDER_RE.search(x) for x in first) if m] != ["8"]:
        raise VerdictError("the crash boot did not log its fixture once")
    cpus = reports(first)
    if len(cpus) != 2 or len(set(cpus)) != 2:
        raise VerdictError("expected one panic report from each of two CPUs, saw apic %s" % (cpus or "none"))
    if last not in body or DUMP in body:
        raise VerdictError("the crash boot was not reset at %r" % last)
    if second.replayed:
        raise VerdictError("the boot after the reset replayed the crashed boot's log: the cut came after its save")
    found = records(second.live)
    if found != [BSP_STOP[1]]:
        raise VerdictError("the record names %s, the winner was 0x%x"
                           % ([hex(x) for x in found] or "nothing", BSP_STOP[1]))
    return "the record named the winner's STOP 0x%x before the log was saved" % BSP_STOP[1]


def next_boot_done(text: str) -> bool:
    boots = split_boots(text)
    if len(boots) > 2:
        return True         # the second boot is over
    return len(boots) == 2 and any(RECORD_RE.search(x) or END_RE.search(x) for x in boots[1].live)


def wait_next_boot(read: Callable[[], str], alive: Callable[[], bool], seconds: int,
                   now: Callable[[], float] = time.monotonic,
                   sleep: Callable[[float], None] = time.sleep) -> None:
    """Return once a log read within the time allows a verdict."""
    end = now() + seconds
    while True:
        gone = not alive()      # asked before the read, which then holds its last words
        done = next_boot_done(read()) or gone
        left = end - now()
        if done and left >= 0:
            return
        if left <= 0:
            raise VerdictError("the boot after the crash reported nothing within %ds" % seconds)
        sleep(min(left, 0.25))


def main(argv: list[str]) -> int:
    want = {"wait": 4, "first-boot": 2}.get(argv[0] if argv else "", 3)
    if len(argv) != want or argv[0] not in ("check", "check-replay", "check-cut", "wait", "first-boot"):
        print(__doc__)
        return 2
    try:
        def read() -> str:
            return pathlib.Path(argv[1]).read_text(encoding="utf-8", errors="replace")

        if argv[0] == "wait":
            wait_next_boot(read, pathlib.Path("/proc", argv[3]).exists, int(argv[2]))
            return 0
        text = read()
        if argv[0] == "first-boot":
            sys.stdout.write(first_boot(text))
            return 0
        if argv[0] == "check-replay":
            print(check_replay(text, argv[2]))
            return 0
        if argv[0] == "check-cut":
            print(check_cut(text, argv[2]))
            return 0
        name, summary = check(text, argv[2])
    except (VerdictError, OSError, ValueError) as exc:
        print(exc)
        return 1
    print("STOP_NAME=%s" % name)
    print(summary)
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
