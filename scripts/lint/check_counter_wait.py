#!/usr/bin/env python3
"""Check 49: a kernel loop that waits by a raw hardware counter goes through smp_wait_t.

A TSC, HPET or ACPI PM timer can stand still or swing, and a loop that ends only when the counter
reaches a value then never ends. smp_wait_over() (src/kernel/smp/smp.c) ends by time while the
counter gets further and by looks once it does not. Three reviews in a row found one more loop
with its own arithmetic (the TPM, the processor startup, the TPM again), so a script looks instead
of a person.

WHAT THIS CHECK JUDGES: every `while`, `for` and `do` loop in src/kernel whose text reads a raw
counter: an rdtsc instruction, one of COUNTERS, a header function that wraps rdtsc, a `now()`
handed in by the caller, or a function of the same file that does any of these. A loop that may do so stands in ALLOWED with its reason, and a call of such a
function is no read either. An entry that matches nothing any more is an error too.

Not judged: the LAPIC calibrator, which reaches its counters through a table and counts every read
(the "irq_timer: calibration" suites run its faults); waits by uptime_ns() or mono_ns() (the clock behind them changes its source when that
stops) and a reader of another file that is not in COUNTERS.

Usage: check_counter_wait.py [--selftest] [--staged] [ROOT]
Exit 0 clean, 1 findings (file:line: text), 2 selftest failure, 3 scan failed.
"""

import re
import subprocess
import sys
from pathlib import Path

COUNTERS = {"mono_tsc_raw", "hpet_read_counter", "acpi_pmtimer_read_value"}
ALLOWED = {
    # The helper and its peers: each ends by a count of its own when the counter does not get further.
    ("src/kernel/smp/smp.c", "smp_wait_begin"): "the helper",
    ("src/kernel/smp/smp.c", "smp_wait_set"): "the helper",
    ("src/kernel/smp/smp.c", "smp_uncounted_tsc"): "a constant beside a read",
    ("src/kernel/smp/smp.c", "smp_wait_over"): "the helper",
    ("src/kernel/smp/smp.c", "smp_measure_tick_rate"): "waits for ticks by smp_wait_over()",
    ("src/kernel/timer.c", "sleep_poll_span"): "sleeps by any counter, at most `reads` reads",
    ("src/kernel/timer.c", "sleep_ms_polled"): "sleeps by the PM timer, at most `cap` reads",
    ("src/kernel/tpm_transport.c", "tpm_t_wait_begin"): "opens a wait that may change CPU",
    ("src/kernel/tpm_transport.c", "tpm_t_wait_tick"): "ends by tpm_t_wait_look(), which counts",
    ("src/kernel/tpm_transport.c", "tpm_t_wait_tick_nobudget"): "ends by tpm_t_wait_look(), which counts",
    ("src/kernel/tpm_transport.c", "tpm_t_budget_arm"): "arms a count beside the deadline",
    ("src/kernel/main/boot_confirm.c", "confirm_poll_key"): "ends at `spin_ceiling` looks whatever the TSC does",
    # No wait: the loop ends by something else and only notes a time.
    ("src/kernel/time/mono_clock.c", "mono_raw_ns"): "one reading, again only when another CPU published one",
    ("src/kernel/time/mono_clock.c", "mono_source_replace"): "tries each source once",
    ("src/kernel/tpm_transport.c", "tpm_t_test_wait_looks"): "a test seam, at most `most` looks",
    ("src/kernel/main/boot_interrupts.c", "entropy_collect_jitter"): "a fixed number of samples",
    ("src/kernel/sched/dpc.c", "drain_queue"): "at most DPC_BATCH_LIMIT calls, each timed",
    ("src/kernel/smbios.c", "walk_structures"): "ends with the table, times a structure",
    ("src/kernel/drivers/virtio/blk_discard.c", "virtio_blk_do_discard"): "times one request",
    ("src/kernel/drivers/virtio/blk_discard.c", "virtio_blk_do_write_zeroes"): "times one request",
    ("src/kernel/drivers/virtio/blk_discard.c", "virtio_blk_do_secure_erase"): "times one request",
}
ASM_RE = re.compile(r'"\s*rdtscp?\b|\b(?:__rdtscp?|_rdtsc|__builtin_ia32_rdtscp?)\s*\(')
NOW_RE = re.compile(r"\bnow\s*\(\s*\)")
NOT_FUNCS = {"if", "while", "for", "switch", "return", "sizeof", "do", "else"}


def blank(text: str) -> str:
    """Comments, and strings that hold no instruction, become spaces; lines stay."""
    def gone(m: re.Match) -> str:
        s = m.group(0)
        return s if s[0] == '"' and ASM_RE.match(s) else re.sub(r"[^\n]", " ", s)
    return re.sub(r'/\*.*?\*/|//[^\n]*|"(?:\\.|[^"\\\n])*"', gone, text, flags=re.S)


def closing(t: str, i: int) -> int:
    """The index after the bracket that closes the one at i."""
    op, cl = t[i], {"(": ")", "{": "}"}[t[i]]
    depth = 0
    while i < len(t):
        depth += (t[i] == op) - (t[i] == cl)
        i += 1
        if depth == 0:
            break
    return i


def functions(t: str) -> list[tuple[str, int, int]]:
    out = []
    for m in re.finditer(r"^[A-Za-z_][^;{}()#=]*?\b(\w+)\s*\(", t, re.M):
        end = closing(t, m.end() - 1)
        body = re.match(r"\s*\{", t[end:])
        if body and m.group(1) not in NOT_FUNCS:
            start = end + body.end() - 1
            out.append((m.group(1), start, closing(t, start)))
    return out


def loops(t: str, start: int, end: int):
    for m in re.finditer(r"\b(while|for|do)\b", t[start:end]):
        first, k = start + m.start(), start + m.end()
        if m.group(1) != "do":
            k = closing(t, t.index("(", k))
        while k < len(t) and t[k].isspace():
            k += 1
        k = closing(t, k) if t[k] == "{" else t.index(";", k)
        if m.group(1) == "do":
            k = t.index(";", k)
        yield first, t[first:k]


def reads(text: str, readers: set[str]) -> bool:
    # A name counts where it is called and where it is handed on as an argument.
    names = set(re.findall(r"\b(\w+)\b(?=\s*[(,)])", text))
    return bool(ASM_RE.search(text) or NOW_RE.search(text) or names & readers)


def scan(name: str, text: str, allowed: dict, shared: set[str]) -> tuple[list[str], set]:
    t = blank(text)
    funcs = functions(t)
    readers, used, grew = set(shared), set(), True
    while grew:
        grew = False
        for f, a, b in funcs:
            if f not in readers and reads(t[a:b], readers):
                if (name, f) in allowed:
                    used.add((name, f))
                else:
                    readers.add(f)
                    grew = True
    lines, out = text.splitlines(), []
    for f, a, b in funcs:
        if (name, f) in allowed:
            continue
        for at, loop in loops(t, a, b):
            if reads(loop, readers):
                n = t.count("\n", 0, at) + 1
                out.append(f"{name}:{n}: {f}(): {lines[n - 1].strip()}")
    return out, used


def sources(root: Path, staged: bool) -> dict[str, str]:
    if staged:
        ls = subprocess.run(["git", "-C", str(root), "ls-files", "-s", "--", "src/kernel", "include/kernel"],
                            capture_output=True, text=True, timeout=60, check=True)  # deadline: 60 s
        rows = [r.split("\t", 1) for r in ls.stdout.splitlines()]
        rows = [(m.split()[1], p) for m, p in rows if p.endswith((".c", ".h"))]
        blobs = subprocess.run(["git", "-C", str(root), "cat-file", "--batch"],
                               input="".join(o + "\n" for o, _ in rows).encode(),
                               capture_output=True, timeout=60, check=True).stdout  # deadline: 60 s
        out, i = {}, 0
        for _, path in rows:
            nl = blobs.index(b"\n", i)
            size = int(blobs[i:nl].split()[2])
            out[path] = blobs[nl + 1:nl + 1 + size].decode("utf-8", "replace")
            i = nl + 2 + size
        return out
    files = [p for d in ("src/kernel", "include/kernel") for p in sorted((root / d).rglob("*.[ch]"))]
    if not files:
        raise OSError(f"no kernel sources under {root}")
    return {str(p.relative_to(root)): p.read_text(encoding="utf-8", errors="replace") for p in files}


def check(files: dict[str, str], allowed: dict) -> list[str]:
    shared = set(COUNTERS)
    for path, text in files.items():
        if path.endswith(".h") and "rdtsc" in text:
            t = blank(text)
            shared |= {f for f, a, b in functions(t) if ASM_RE.search(t[a:b])}
    out, used = [], set()
    for path, text in files.items():
        if "/test/" in path or not path.startswith("src/kernel/"):
            continue
        # Cheap first look: most files read no counter at all.
        if not (ASM_RE.search(text) or NOW_RE.search(text) or any(c in text for c in shared)):
            continue
        found, u = scan(path, text, allowed, shared)
        out += found
        used |= u
    out += [f"{p}: {f}() reads no raw counter any more: take it out of ALLOWED"
            for p, f in allowed if p in files and (p, f) not in used]
    return out


def selftest() -> int:
    asm = 'static uint64_t my_tsc(void)\n{\n    __asm__ volatile ("rdtsc" : "=a"(lo), "=d"(hi));\n    return lo;\n}\n'
    bad = {
        "the deadline of the TPM, behind a helper": asm +
            "static int tick(struct w *w)\n{\n    return my_tsc() < w->deadline;\n}\n"
            "int poll(void)\n{\n    do {\n        if (ready())\n            return 0;\n    } while (tick(&w));\n    return -1;\n}\n",
        "a while on a shared counter": "void f(void)\n{\n    while (mono_tsc_raw() < end)\n        pause();\n}\n",
        "a for with the instruction in it": 'void f(void)\n{\n    for (;;) {\n        __asm__ volatile("rdtscp" : "=a"(lo));\n        if (lo > e) break;\n    }\n}\n',
        "a counter handed in": "int f(uint64_t (*now)(void))\n{\n    while (now() - s < span) { }\n    return 0;\n}\n",
        "a counter handed on": asm + "void f(void)\n{\n    while (left(my_tsc, 5)) { }\n}\n",
        "the PM timer": "void f(void)\n{\n    while (acpi_pmtimer_read_value() != v) { }\n}\n",
        "a wrapper in a header": "void f(void)\n{\n    while (hdr_tsc() < e) { }\n}\n",
    }
    good = {
        "the helper": "void f(void)\n{\n    smp_wait_begin(&w, 5u);\n    while (!smp_wait_over(&w))\n        pause();\n}\n",
        "a reading outside the loop": asm + "void f(void)\n{\n    uint64_t t = my_tsc();\n    while (busy()) { }\n    log(my_tsc() - t);\n}\n",
        "a comment and a message": 'void f(void)\n{\n    while (busy()) { /* rdtsc() */ log("no rdtsc here"); }\n}\n',
        "the monotonic clock": "void f(void)\n{\n    while (uptime_ns() < e) { }\n}\n",
    }
    header = {"include/kernel/h.h": 'static inline uint64_t hdr_tsc(void)\n{\n    __asm__ volatile ("rdtsc" : "=a"(lo));\n    return lo;\n}\n'}
    fails = [f"missed: {k}" for k, v in bad.items() if not check({**header, "src/kernel/t.c": v}, {})]
    fails += [f"false hit: {k}" for k, v in good.items() if check({**header, "src/kernel/t.c": v}, {})]
    tpm = {"src/kernel/t.c": next(iter(bad.values()))}
    if check(tpm, {("src/kernel/t.c", "tick"): "bounded"}):
        fails.append("an allowed helper still counts")
    if not check({"src/kernel/t.c": good["the helper"]}, {("src/kernel/t.c", "f"): "gone"}):
        fails.append("a dead exception passes")
    for f in fails:
        print("selftest: " + f)
    return 2 if fails else 0


def main(argv: list[str]) -> int:
    if "--selftest" in argv:
        return selftest()
    rest = [a for a in argv if not a.startswith("--")]
    try:
        out = check(sources(Path(rest[0] if rest else "."), "--staged" in argv), ALLOWED)
    except (OSError, ValueError, IndexError, subprocess.SubprocessError) as e:
        print(f"scan failed: {e}")
        return 3
    for line in out:
        print(line)
    return 1 if out else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
