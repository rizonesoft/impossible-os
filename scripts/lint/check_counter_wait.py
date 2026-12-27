#!/usr/bin/env python3
"""Check 49: a kernel loop that waits by a raw hardware counter goes through smp_wait_t.

A TSC, HPET or ACPI PM timer can stand still or swing, and a loop that ends only when the counter
reaches a value then never ends. smp_wait_over() (src/kernel/smp/smp.c) ends by time while the
counter gets further and by looks once it does not. Three reviews in a row found one more loop
with its own arithmetic (the TPM, the processor startup, the TPM again), so a script looks instead
of a person.

WHAT THIS CHECK JUDGES: every `while`, `for` and `do` loop in src/kernel whose text reads a raw
counter: an rdtsc instruction, one of COUNTERS, a header function that wraps rdtsc, a function of
no argument handed in by the caller, a local that is set to one of these by its name, or a function
of the same file that does any of these. A loop that may do so stands in ALLOWED with its reason,
and a call of such a function is no read either. An entry that matches nothing any more is an error too.

Not judged: the LAPIC calibrator, which reaches its counters through a table and counts every read
(the "irq_timer: calibration" suites run its faults); waits by uptime_ns() or mono_ns() (the clock behind them changes its source when that
stops) and a reader of another file that is not in COUNTERS.
This is a check of text and not of data flow: a counter that reaches a loop through a cast, a
conditional, a table, a member or another file is not seen, and is left to the review.

THE RATE IS JUDGED TOO: the clock may refuse the TSC at any time, and from then on its owner
(boot_timing_tsc_freq(), mono_tsc_hz()) answers 0. A copy kept elsewhere brings the refused counter
back; five reviews found five copies. So nobody but the owner keeps the rate in a variable of file
scope or in a structure, under a rate's name or by assignment, and nobody else reads the loader's
number (`timing.tsc_freq`). Exceptions stand in ALLOWED_RATE with their reason.

A TIME MADE OF TWO READINGS IS JUDGED IN THE BOOT'S OWN CODE: one of the two may have gone back or
come from a refused TSC, and seven findings were each one more place that subtracted for itself. So
in SPAN_FILES only the functions in SPAN_OWNERS take one reading or time from another, or divide by
a rate; everyone else asks them, and they say when there is no time. An operand is a reading by its
last name (READING_RE), so a difference of two durations or two counts is none.

Usage: check_counter_wait.py [--selftest] [--staged] [ROOT]
Exit 0 clean, 1 findings (file:line: text), 2 selftest failure, 3 scan failed.
"""

import re
import subprocess
import sys
from pathlib import Path

COUNTERS = {"mono_tsc_raw", "hpet_read_counter", "hpet_device_count", "hpet_ns", "acpi_pmtimer_read_value"}
ALLOWED = {
    # The helper and its peers: each ends by a count of its own when the counter does not get further.
    ("src/kernel/smp/smp.c", "smp_wait_begin"): "the helper",
    ("src/kernel/smp/smp.c", "smp_wait_set"): "the helper",
    ("src/kernel/smp/smp.c", "smp_uncounted_tsc"): "a constant beside a read",
    ("src/kernel/smp/smp.c", "smp_wait_over"): "the helper",
    ("src/kernel/smp/smp.c", "smp_measure_tick_rate"): "waits for ticks by smp_wait_over()",
    ("src/kernel/tpm_transport.c", "tpm_t_wait_begin_at"): "opens a wait that may change CPU",
    ("src/kernel/tpm_transport.c", "tpm_t_wait_tick"): "ends by tpm_t_wait_look(), which counts",
    ("src/kernel/tpm_transport.c", "tpm_t_wait_tick_nobudget"): "ends by tpm_t_wait_look(), which counts",
    ("src/kernel/tpm_transport.c", "tpm_t_test_wait"): "a test seam, ends by tpm_t_wait_look() or its test",
    # No wait: the loop ends by something else and only notes a time.
    ("src/kernel/time/mono_clock.c", "mono_raw_ns"): "one reading, again only when another CPU published one",
    ("src/kernel/time/mono_clock.c", "mono_source_replace"): "tries each source once",
    ("src/kernel/drivers/hpet.c", "hpet_count_from"): "one reading, again only when another CPU moved the epoch",
    ("src/kernel/timer.c", "timer_stall_across"): "asks which clock is in use, again only when that changed",
    ("src/kernel/timer.c", "counter_advances"): "at most COUNTER_STILL_READS reads",
    ("src/kernel/main/boot_interrupts.c", "entropy_collect_jitter"): "a fixed number of samples",
    ("src/kernel/sched/dpc.c", "drain_queue"): "at most DPC_BATCH_LIMIT calls, each timed",
    ("src/kernel/smbios.c", "walk_structures"): "ends with the table, times a structure",
    ("src/kernel/drivers/virtio/blk_discard.c", "virtio_blk_do_discard"): "times one request",
    ("src/kernel/drivers/virtio/blk_discard.c", "virtio_blk_do_write_zeroes"): "times one request",
    ("src/kernel/drivers/virtio/blk_discard.c", "virtio_blk_do_secure_erase"): "times one request",
}
ALLOWED_RATE = {
    ("src/kernel/boot_timing.c", "*"): "the owner",
    ("src/kernel/time/mono_clock.c", "*"): "the owner",
    ("src/kernel/smp/smp.c", "s_tick_tsc_hz"): "measured only when the owner has none; read by smp_tsc_hz(), which asks for the refusal first",
    ("src/kernel/hw_profile.c", "p->tsc_mhz"): "a figure in the report on the machine",
    ("src/kernel/drivers/lapic.c", "cal_loader_tsc_hz"): "the calibration, which decides the refusal",
    ("src/kernel/vpd.c", "vpd_render_info_header"): "a figure on the screen before the owner starts",
}
SPAN_FILES = {f"src/kernel/{f}" for f in (
    "boot_timing.c", "boot_perf_budget.c", "vpd.c", "main/boot_progress.c", "main/boot_trend.c",
    "main/boot_health.c", "main/boot_load_status.c", "main/boot_storage.c", "main/boot_desktop.c")}
SPAN_OWNERS = {("src/kernel/boot_timing.c", "boot_ms_at"), ("src/kernel/boot_timing.c", "boot_ms_span")}
READING_RE = re.compile(r"(?:^|_)(?:tsc|now|then|start|started|next|end|entry|jump|earlier|later|begin|mark|time|times|ms|at|t0|t1|bs)$")
# A name with its fields, indexes and an empty call: a.b[i + 1].c, rdtsc().
OPERAND = r"[A-Za-z_]\w*(?:\[[^\]]*\]|\(\s*\)|(?:\.|->)\w+)*"
MINUS_RE = re.compile(rf"({OPERAND})\s*\)*\s*-=?(?![->])\s*(?:\(\s*\w+\s*\)\s*)?\(*\s*({OPERAND})")
PER_RATE_RE = re.compile(r"/\s*\(*\s*(?:\w+(?:\.|->))*\w*(?:hz|freq)\b")
RATE_CALL = r"\b(?:boot_timing_tsc_freq|mono_tsc_hz|smp_tsc_hz)\s*\("
RATE_NAME_RE = re.compile(r"\b(\w*tsc\w*(?:hz|freq|rate|per_[mun]s))\b\s*(?:=|;|\[|BLK_GLOBAL_INIT)", re.I)
ASSIGN_RE = re.compile(r"(\b[\w.\[\]]+(?:->[\w.\[\]]+)*)\s*=(?!=)([^;]*);")
ASM_RE = re.compile(r'"(?:(?:[^"\\\n]|\\[nt])*(?:;|\\n|\\t))?\s*rdtscp?\b[^"\n]*"\s*[:);"]|\b(?:__rdtscp?|_rdtsc|__builtin_ia32_rdtscp?)\s*\(')
NOW_RE = re.compile(r"\bnow\s*\(\s*\)")
# A function handed in that takes nothing and gives a number of 32 or 64 bits.
HANDED_RE = re.compile(r"\bu?int(?:32|64)_t\s*\(\s*\*\s*(\w+)\s*\)\s*\(\s*void\s*\)")
# The same behind a name: typedef uint64_t (*clock_fn)(void), then a parameter `clock_fn name`.
HANDED_TYPE_RE = re.compile(r"\btypedef\s+u?int(?:32|64)_t\s*\(\s*\*\s*(\w+)\s*\)\s*\(\s*void\s*\)\s*;")
# What gives a time of the boot or a reading, for a local that keeps one.
READER_RE = re.compile(r"\b(?:boot_get_elapsed_ms|boot_ms_since_start|mono_tsc_raw|\w*rdtscp?)\s*\(")
NOT_FUNCS = {"if", "while", "for", "switch", "return", "sizeof", "do", "else"}


def blank(text: str) -> str:
    """Comments, and strings that hold no instruction, become spaces; lines stay."""
    def gone(m: re.Match) -> str:
        s = m.group(0)
        return s if s[0] == '"' and ASM_RE.match(s + ":") else re.sub(r"[^\n]", " ", s)
    text = re.sub(r'/\*.*?\*/|//[^\n]*|"(?:\\.|[^"\\\n])*"', gone, text, flags=re.S)
    # An attribute stands between a function's type and its name.
    return re.sub(r"\b__attribute__\s*\(\((?:[^()]|\([^()]*\))*\)\)", gone, text)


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


def local_readers(body: str, known: set[str]) -> set[str]:
    """The locals of a function that are set to a reader, or to such a local."""
    found: set[str] = set()
    pairs = re.findall(r"\b(\w+)\s*=\s*&?\s*(\w+)\s*[;,]", body)
    while more := {to for to, by in pairs if by in known | found} - found:
        found |= more
    return found


def scan(name: str, text: str, allowed: dict, shared: set[str], types: set[str] = frozenset()) -> tuple[list[str], set]:
    t = blank(text)
    funcs = functions(t)
    readers, used, grew = set(shared), set(), True
    while grew:
        grew = False
        for f, a, b in funcs:
            if f not in readers and reads(t[a:b], readers | local_readers(t[a:b], readers)):
                if (name, f) in allowed:
                    used.add((name, f))
                else:
                    readers.add(f)
                    grew = True
    lines, out = text.splitlines(), []
    for f, a, b in funcs:
        head = t[max(t.rfind("}", 0, a), t.rfind(";", 0, a), 0):a]
        handed = set(HANDED_RE.findall(head)) | {n for ty, n in re.findall(r"\b(\w+)\s+(\w+)\s*[,)]", head) if ty in types}
        handed |= local_readers(t[a:b], readers | handed)
        hits = [at for at, loop in loops(t, a, b) if reads(loop, readers | handed)]
        if (name, f) in allowed:
            used.update({(name, f)} if hits else set())
            continue
        for at in hits:
            n = t.count("\n", 0, at) + 1
            out.append(f"{name}:{n}: {f}(): {lines[n - 1].strip()}")
    return out, used


def rates(name: str, text: str, allowed: dict) -> tuple[list[str], set]:
    """Copies of the TSC's rate, and reads of the loader's number, outside the owner."""
    t = blank(text)
    if (name, "*") in allowed:
        return [], {(name, "*")}
    lines, out, used = text.splitlines(), [], set()

    def hit(at: int, keys: tuple, what: str) -> None:
        ok = [k for k in keys if (name, k) in allowed]
        if ok:
            used.update((name, k) for k in ok)
            return
        n = t.count("\n", 0, at) + 1
        out.append(f"{name}:{n}: {what}: {lines[n - 1].strip()}")

    funcs = functions(t)
    outside = list(t)
    for _, a, b in funcs:
        outside[a:b] = re.sub(r"[^\n]", " ", t[a:b])
    outside = "".join(outside)
    # The fields of a record are judged where one is filled in.
    while (inner := re.sub(r"\{([^{}]*)\}", lambda m: " " + re.sub(r"[^\n]", " ", m.group(1)) + " ", outside)) != outside:
        outside = inner
    for m in RATE_NAME_RE.finditer(outside):
        if outside.count("(", 0, m.start()) == outside.count(")", 0, m.start()):
            hit(m.start(1), (m.group(1),), f"{m.group(1)} keeps the TSC's rate")
    for f, a, b in funcs:
        body = t[a:b]
        for m in re.finditer(r"\btiming\s*\.\s*tsc_freq\b", body):
            hit(a + m.start(), (f,), f"{f}() reads the loader's rate past the owner")
        held: set[str] = set()
        for m in ASSIGN_RE.finditer(body):
            # A count divided by the rate is a time, and a test of the rate is no copy.
            to, value = m.group(1), re.sub(r"[/%]\s*\w+\b(?!\s*\()|\b\w+\s*\?", " ", m.group(2))
            if not re.search(RATE_CALL, value) and not (held & set(re.findall(r"\w+", value))):
                continue
            base = re.match(r"\w+", to)
            own = base and "->" not in to and not re.search(rf"\bstatic\b[^;{{}}]*\b{base.group(0)}\b", body) and re.search(
                rf"\b(?:u?int\w*|int|\w+_t|struct\s+\w+)\s+(?:[^;{{}}]*,\s*)?{base.group(0)}\b", body[:m.end(1)])
            if own:
                held.add(base.group(0))
            else:
                hit(a + m.start(1), (to, f), f"{f}() keeps the TSC's rate in {to}")
    return out, used


def is_reading(operand: str) -> bool:
    bare = re.sub(r"\[[^\]]*\]|\(\s*\)", "", operand)
    return bool(READING_RE.search(re.split(r"\.|->", bare)[-1]) or bare.endswith("tsc"))


def check_spans(files: dict[str, str], owners: set) -> list[str]:
    """Times made of two readings outside the one place that says when there is none."""
    out = []
    for path in sorted(SPAN_FILES & set(files)):
        t = blank(files[path])
        lines, own = files[path].splitlines(), [(a, b) for f, a, b in functions(t) if (path, f) in owners]
        hits = [m.start() for m in MINUS_RE.finditer(t) if is_reading(m.group(1)) or is_reading(m.group(2))]
        for _, a, b in functions(t):
            held = {m.group(1) for m in ASSIGN_RE.finditer(t[a:b]) if READER_RE.search(m.group(2))}
            hits += [m.start() for m in MINUS_RE.finditer(t, a, b) if {m.group(1), m.group(2)} & held and m.start() not in hits]
        for at in hits + [m.start() for m in PER_RATE_RE.finditer(t)]:
            if not any(a <= at < b for a, b in own):
                n = t.count("\n", 0, at) + 1
                out.append(f"{path}:{n}: makes a time of its own, ask boot_ms_between(): {lines[n - 1].strip()}")
    return out + [f"{p}: gone, take it out of SPAN_FILES" for p in SPAN_FILES - set(files) if len(files) > 50]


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


def check_rates(files: dict[str, str], allowed: dict) -> list[str]:
    out, used = [], set()
    for path, text in files.items():
        if "/test/" in path or "tsc" not in text:
            continue
        found, u = rates(path, text, allowed)
        out += found
        used |= u
    return out + [f"{p}: {k} keeps no rate any more: take it out of ALLOWED_RATE"
                  for p, k in allowed if p in files and (p, k) not in used]


def check(files: dict[str, str], allowed: dict) -> list[str]:
    shared = set(COUNTERS)
    types = {n for text in files.values() if "typedef" in text for n in HANDED_TYPE_RE.findall(blank(text))}
    for path, text in files.items():
        if path.endswith(".h") and "rdtsc" in text:
            t = blank(text)
            shared |= {f for f, a, b in functions(t) if ASM_RE.search(t[a:b])}
    out, used = [], set()
    for path, text in files.items():
        if "/test/" in path or not path.startswith("src/kernel/"):
            continue
        # Cheap first look: most files read no counter at all.
        if not (ASM_RE.search(text) or NOW_RE.search(text) or HANDED_RE.search(text) or any(c in text for c in shared | types)):
            continue
        found, u = scan(path, text, allowed, shared, types)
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
        "a counter handed in by another name": "int f(uint64_t (*read_clock)(void))\n{\n    while (read_clock() - s < span) { }\n    return 0;\n}\n",
        "a fence before the instruction": 'void f(void)\n{\n    do {\n        __asm__ volatile("lfence; rdtsc" : "=a"(lo) :: "memory");\n    } while (lo < e);\n}\n',
        "a fence and a new line before it": 'void f(void)\n{\n    do {\n        __asm__ volatile("lfence\\n\\trdtsc" : "=a"(lo));\n    } while (lo < e);\n}\n',
        "a counter handed on": asm + "void f(void)\n{\n    while (left(my_tsc, 5)) { }\n}\n",
        "a counter handed in by a type": "typedef uint64_t (*clock_fn)(void);\nint f(clock_fn read_clock, uint64_t s)\n{\n    while (read_clock() - s < 5) { }\n    return 0;\n}\n",
        "a local that holds one": "typedef uint64_t (*clock_fn)(void);\nvoid f(clock_fn read_clock)\n{\n    clock_fn sample = read_clock;\n    while (sample() < 500) { }\n}\n",
        "a function with an attribute": "static void __attribute__((noinline, section(\".x\"))) f(void)\n{\n    while (hpet_ns() < 500) { }\n}\n",
        "a function that reads by a local": "typedef uint64_t (*clock_fn)(void);\nstatic uint64_t sample(void)\n{\n    clock_fn read = mono_tsc_raw;\n    return read();\n}\nvoid f(void)\n{\n    while (sample() < 500) { }\n}\n",
        "the HPET of a device": "void f(void)\n{\n    while (hpet_device_count(0) < end) { }\n}\n",
        "the HPET in ns": "void f(void)\n{\n    while (hpet_ns() < end) { }\n}\n",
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
    kept = {
        "the copy of the TPM": "static uint64_t s_tsc_per_ms;\nvoid i(void)\n{\n    s_tsc_per_ms = boot_timing_tsc_freq() / 1000u;\n}\n",
        "a rate of its own": "BLK_GLOBAL uint64_t tsc_per_us BLK_GLOBAL_INIT(2000);\n",
        "a limit made of the rate": "static uint64_t s_most;\nvoid i(void)\n{\n    uint64_t hz = mono_tsc_hz();\n    s_most = hz / 10000u;\n}\n",
        "a copy that a function keeps": "void i(void)\n{\n    static uint64_t rate;\n    rate = mono_tsc_hz(); /* tsc */\n}\n",
        "a copy in a structure": "void i(struct w *w)\n{\n    w->rate = boot_timing_tsc_freq();\n}\n",
        "the loader's number": "void i(void)\n{\n    uint64_t f = g_boot_info.timing.tsc_freq;\n    log(f);\n}\n",
    }
    asked = {
        "a local": "void i(void)\n{\n    uint64_t hz = boot_timing_tsc_freq(), us;\n    us = d / hz;\n    log(us);\n}\n",
        "a parameter": "uint64_t f(uint32_t us, uint64_t tsc_hz);\nuint64_t f(uint32_t us, uint64_t tsc_hz)\n{\n    return us * tsc_hz;\n}\n",
        "a comparison": "static int s_on;\nvoid i(void)\n{\n    if (boot_timing_tsc_freq() == 0)\n        s_on = 0;\n}\n",
    }
    fails += [f"missed: {k}" for k, v in kept.items() if not check_rates({"src/kernel/t.c": v}, {})]
    fails += [f"false hit: {k}" for k, v in asked.items() if check_rates({"src/kernel/t.c": v}, {})]
    if check_rates({"src/kernel/t.c": kept["the copy of the TPM"]}, {("src/kernel/t.c", "s_tsc_per_ms"): "x"}):
        fails.append("an allowed copy still counts")
    if not check_rates({"src/kernel/t.c": asked["a local"] + "/* tsc */"}, {("src/kernel/t.c", "gone"): "x"}):
        fails.append("a dead rate exception passes")
    own = "src/kernel/boot_timing.c"
    spans = {
        "the loader's stages": "void f(void)\n{\n    x = g.timing.gop_end - g.timing.gop_start;\n}\n",
        "the steps of the dump": "void f(void)\n{\n    d[i] = ms_vals[i + 1] - ms_vals[i], t = times[i + 1] - times[i];\n}\n",
        "the stage report": "void f(void)\n{\n    d = rdtsc() - s_entry_tsc;\n}\n",
        "a time behind a cast": "void f(void)\n{\n    d = (uint64_t)(now - (uint64_t)t0);\n}\n",
        "a difference on two lines": "void f(void)\n{\n    d = t.kernel_load_end -\n        t.kernel_load_start;\n}\n",
        "a conversion": "void f(void)\n{\n    d = ticks * 1000u / s_tsc_freq;\n}\n",
        "two locals": "void f(void)\n{\n    uint32_t before = boot_get_elapsed_ms(), after;\n    probe();\n    after = boot_get_elapsed_ms();\n    d = after - before;\n}\n",
        "a mark that is taken off": "void f(void)\n{\n    d -= start;\n}\n",
    }
    fails += [f"missed: {k}" for k, v in spans.items() if not check_spans({own: v}, set())]
    fails += [f"false hit: an owner, {k}" for k, v in spans.items() if check_spans({own: v}, {(own, "f")})]
    if check_spans({own: "void f(void)\n{\n    d = cur_dur - prev_dur + (n - 1) + SIZE - pos + p->x - 1;\n}\n"}, set()):
        fails.append("false hit: durations, counts and sizes")
    for f in fails:
        print("selftest: " + f)
    return 2 if fails else 0


def main(argv: list[str]) -> int:
    if "--selftest" in argv:
        return selftest()
    rest = [a for a in argv if not a.startswith("--")]
    try:
        files = sources(Path(rest[0] if rest else "."), "--staged" in argv)
        out = check(files, ALLOWED) + check_rates(files, ALLOWED_RATE) + check_spans(files, SPAN_OWNERS)
    except (OSError, ValueError, IndexError, subprocess.SubprocessError) as e:
        print(f"scan failed: {e}")
        return 3
    for line in out:
        print(line)
    return 1 if out else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
