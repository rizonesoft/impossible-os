#!/usr/bin/env python3
"""Content-addressed evidence receipts for the overnight pipeline.

Replaces wall-clock evidence expiry (the section-commit gate's 30-min TTLs)
with content binding: a build or review receipt stays valid for as long as
the content it attests to -- build inputs, configuration, and toolchain --
is byte-identical, and dies the moment any of it changes. That is strictly
stronger than a TTL (a 29-min-old receipt over changed content was never
valid; a 3-hour-old receipt over unchanged content always was) and stops
slow external reviews from forcing expensive build/test/review reruns.

Two fingerprints:

  build_input_key(project)   sha256 over the git state of the BUILD INPUT
                             paths only (src/ include/ user/ resources/
                             tools/ Makefile* scripts/build.sh linker
                             scripts): HEAD tree entries + worktree diff +
                             untracked file content hashes. TODO/doc edits
                             after a build do NOT invalidate it; any source
                             edit does.
  toolchain_key()            sha256 over the version banners of clang-19,
                             nasm, ld.lld-19.

CLI (called by scripts/build.sh and the section-commit gate):

  receipts.py record-build PROJECT_DIR   write build/build-receipt.json
                                         (call ONLY after === BUILD OK ===)
  receipts.py check-build PROJECT_DIR    exit 0 iff the receipt matches the
                                         CURRENT tree + toolchain

Stdlib only; importable as a module by hooks (sys.path insert).
"""
from __future__ import annotations

import hashlib
import json
import os
import re
import subprocess
import sys
import time
from pathlib import Path

# Paths whose content feeds the kernel build. scripts/ is deliberately NOT
# included wholesale -- runner/tooling scripts change without affecting the
# compiled image; build.sh itself and the Makefiles are the build-config
# surface that must invalidate.
BUILD_INPUT_PATHS = [
    "src", "include", "user", "resources", "tools", "abi",
    "Makefile", "scripts/build.sh", "boot.conf",
]

TOOLCHAIN_CMDS = [
    ["clang-19", "--version"],
    ["nasm", "-v"],
    ["ld.lld-19", "--version"],
]


_UNSET = object()


class ReceiptContext:
    """Operation-local cache and bounded subprocess runner for receipt checks.

    Shares one git worktree inventory (`staged`, `changed`, `untracked`), `build_input_key`,
    `toolchain_key`, and `image_key` across build/suite/smoke/rollover checks in the same
    operation, and bounds every subprocess to `remaining(cap)` (using `run` when supplied)."""

    def __init__(self, project: Path, *, run=None, remaining=None):
        self.project = Path(project)
        self._run = run
        self._remaining = remaining
        self._inventory = _UNSET
        self._build_key = _UNSET
        self._toolchain_key = _UNSET
        self._image_key = _UNSET
        self._make_tools = _UNSET
        self.timed_out = False

    def _timeout(self, cap: float) -> float | None:
        if self._remaining is None:
            return cap
        left = float(self._remaining(cap))
        if left <= 0:
            self.timed_out = True
            return None
        return min(cap, left)

    def run_cmd(self, cmd: list[str], *, cwd: Path | None = None,
                input_bytes: bytes | None = None, timeout: float = 60):
        t = self._timeout(timeout)
        if t is None:
            return None
        try:
            if self._run is not None:
                return self._run(cmd, cwd=cwd, input_bytes=input_bytes, timeout=t)
            return subprocess.run(cmd, cwd=str(cwd) if cwd is not None else None,
                                  input=input_bytes, capture_output=True, timeout=t)
        except subprocess.TimeoutExpired:
            self.timed_out = True
            return None
        except Exception:
            return None

    def git(self, *args: str, timeout: float = 60) -> str | None:
        r = self.run_cmd(["git", "-C", str(self.project), *args], timeout=timeout)
        if r is None or r.returncode != 0:
            return None
        out = r.stdout
        return out.decode("utf-8", "replace") if isinstance(out, bytes) else out

    def worktree_inventory(self) -> tuple[str, str, str] | None:
        if self._inventory is _UNSET:
            staged = self.git("ls-files", "-s", "-z")
            changed = None if staged is None else self.git("diff", "--no-renames", "--name-only", "-z")
            untracked = None if changed is None else self.git("ls-files", "-z", "--others", "--exclude-standard")
            self._inventory = None if untracked is None else (staged, changed, untracked)
        return self._inventory

    def unstaged_smoke_inputs(self) -> list[str] | None:
        inv = self.worktree_inventory()
        if inv is None:
            return None
        _staged, changed, untracked = inv
        return sorted({p for p in changed.split("\x00") + untracked.split("\x00")
                       if p and smoke_input_member(p)})

    def build_input_key(self) -> str | None:
        if self._build_key is _UNSET:
            self._build_key = build_input_key(self.project, ctx=self)
        return self._build_key

    def make_vars(self, names: tuple[str, ...]) -> dict[str, str] | None:
        if self._make_tools is _UNSET or not isinstance(self._make_tools, dict) or not all(n in self._make_tools for n in names):
            got = _effective_make_vars(self.project, names, ctx=self)
            if got is None:
                return None
            if isinstance(self._make_tools, dict):
                self._make_tools.update(got)
            else:
                self._make_tools = dict(got)
        return self._make_tools

    def make_tools(self) -> dict[str, str] | None:
        return self.make_vars(("CC", "AS", "LD"))

    def toolchain_key(self) -> str | None:
        if self._toolchain_key is _UNSET:
            self._toolchain_key = toolchain_key(self.project, ctx=self)
        return self._toolchain_key

    def image_key(self) -> str:
        if self._image_key is _UNSET:
            self._image_key = image_key(self.project)
        return self._image_key


def _git(project: Path, *args: str, timeout: int = 60, ctx: ReceiptContext | None = None) -> str | None:
    if ctx is not None:
        return ctx.git(*args, timeout=timeout)
    try:
        r = subprocess.run(["git", "-C", str(project), *args],
                           capture_output=True, timeout=timeout)
        return r.stdout.decode("utf-8", "replace") if r.returncode == 0 else None
    except Exception:
        return None


def _worktree_blob_map(project: Path, member, ctx: ReceiptContext | None = None) -> dict[str, str] | None:
    """{path: blob sha of its working-tree content} for every tracked or untracked (not ignored) file that
    `member` accepts. An unchanged tracked file takes its index blob; a file that differs from the index or
    is untracked is hashed, so the same bytes give the same map staged or not. A deleted file is absent.
    None when git cannot answer."""
    if ctx is not None:
        inv = ctx.worktree_inventory()
        if inv is None:
            return None
        staged, changed, untracked = inv
    else:
        staged = _git(project, "ls-files", "-s", "-z")
        changed = _git(project, "diff", "--no-renames", "--name-only", "-z")
        untracked = _git(project, "ls-files", "-z", "--others", "--exclude-standard")
        if staged is None or changed is None or untracked is None:
            return None
    blobs: dict[str, str] = {}
    for entry in staged.split("\x00"):
        header, _, path = entry.partition("\t")
        parts = header.split()
        if path and len(parts) == 3 and member(path):
            blobs[path] = parts[1]
    redo = sorted({p for p in changed.split("\x00") + untracked.split("\x00") if p and member(p)})
    for path in redo:
        blobs.pop(path, None)
    present = [p for p in redo if (project / p).is_file()]
    if present:
        payload = "\n".join(present).encode()
        if ctx is not None:
            r = ctx.run_cmd(["git", "-C", str(project), "hash-object", "--stdin-paths"],
                            input_bytes=payload, timeout=120)
            if r is None:
                return None
        else:
            try:
                r = subprocess.run(["git", "-C", str(project), "hash-object", "--stdin-paths"],
                                   input=payload, capture_output=True, timeout=120)
            except Exception:
                return None
        out = r.stdout.decode() if isinstance(r.stdout, bytes) else r.stdout
        shas = out.split()
        if r.returncode != 0 or len(shas) != len(present):
            return None
        blobs.update(zip(present, shas))
    return blobs


_MAKE_DEFAULT_RE = re.compile(r"^([A-Z][A-Z0-9_]*)[ \t]*\?=[ \t]*(.*?)[ \t]*$")  # parser-allow: Makefile `?=` lines
_MAKE_REF_RE = re.compile(r"\$\(([A-Z][A-Z0-9_]*)\)")
# parser-allow: Makefile assignments and references, to find what only the environment can set
_MAKE_ASSIGN_RE = re.compile(r"^[ \t]*(?:override[ \t]+|export[ \t]+)?(?:define[ \t]+)?([A-Z][A-Z0-9_]*)\b"
                             r"(?:[ \t]*(?:::=|:=|\?=|\+=|!=|=)|[ \t]*$)", re.M)
_MAKE_ANY_REF_RE = re.compile(r"\$[({]([A-Z][A-Z0-9_]*)[)}]")
_MAKE_SUBDIR_RE = re.compile(r"\$\(MAKE\)[^\n]*?-C[ \t]+([A-Za-z0-9_./-]+)")  # parser-allow: literal sub-make dirs
# Names the Makefile reads that do not change what is built: make's own variables, the test target's suite
# and output switches, SOURCE_DATE_EPOCH, which build.sh derives from the tree for reproducible stamps,
# QEMU_TIMEOUT (only the USB and NVMe test launches read it) and TODO_GRAPH_MD (where the rendered TODO graph
# is written). A name added here must feed no image-producing recipe.
_MAKE_NOT_CONFIG = frozenset({"CURDIR", "MAKE", "MAKECMDGOALS", "MAKEFLAGS", "MAKELEVEL", "QUIET", "SUITE",
                              "SOURCE_DATE_EPOCH", "QEMU_TIMEOUT", "TODO_GRAPH_MD"})


def _make_var_inventory(project: Path) -> tuple[dict[str, str | None], set[str]] | None:
    """Return `(knobs, assigned)` for `project/Makefile` and its sub-Makefiles.
    `knobs` maps every `?=` and unassigned referenced variable to its default;
    `assigned` is the set of every variable assigned in those Makefiles (with `?=`, `:=`, `=`, `+=`).
    Returns None when a Makefile exists but cannot be read."""
    try:
        text = (project / "Makefile").read_text(errors="replace")
    except FileNotFoundError:
        return {}, set()  # fail-direction: no Makefile has no knobs, and nothing builds without one
    except OSError:
        return None
    # The sub-makes it runs (`$(MAKE) -C dir`) read the same environment: the loader's EXTRA_CFLAGS.
    for sub in sorted(set(_MAKE_SUBDIR_RE.findall(text))):
        try:
            text += "\n" + (project / sub / "Makefile").read_text(errors="replace")
        except OSError:
            return None
    seen: dict[str, list[str]] = {}
    for line in text.splitlines():
        m = _MAKE_DEFAULT_RE.match(line)
        if m:
            seen.setdefault(m.group(1), []).append(m.group(2))
    knobs: dict[str, str | None] = {name: values[0] if len(values) == 1 else None
                                    for name, values in seen.items() if name not in _MAKE_NOT_CONFIG}
    assigned = set(_MAKE_ASSIGN_RE.findall(text))
    for name in set(_MAKE_ANY_REF_RE.findall(text)) - assigned - _MAKE_NOT_CONFIG:
        knobs.setdefault(name, "")
    return knobs, assigned - _MAKE_NOT_CONFIG


def _make_knobs(project: Path) -> dict[str, str | None] | None:
    """{name: default} for every variable the environment can set for the build: each `NAME ?= value`
    (the default is the literal value, `$(OTHER)` references to other knobs resolved; None when the
    Makefile assigns it in more than one branch, its default then decided by the other knobs, which are in
    the key themselves), and each name the Makefile reads but never assigns, such as KERNEL_EXTRA_CFLAGS
    (default empty), less _MAKE_NOT_CONFIG. None when the Makefile exists but cannot be read."""
    inv = _make_var_inventory(project)
    return None if inv is None else inv[0]


# Effective image-producing compiler, assembler, linker, and flavor flag variables always
# queried from GNU Make so overrides under `MAKEFLAGS=-e` (including `:=` variables such as
# KERNEL_UBSAN_CHECKS) change the build configuration key even when not declared with `?=`.
_MAKE_EFFECTIVE_FLAG_VARS = frozenset({
    "CC", "AS", "LD", "OBJCOPY", "AR",
    "CFLAGS", "ASFLAGS", "LDFLAGS",
    "KERNEL_TU_FLAGS", "KERNEL_UBSAN_CHECKS", "KERNEL_FLAVOR_LINE",
})


# parser-allow: a word of MAKEFLAGS/GNUMAKEFLAGS that assigns a variable (`=`, `:=`, `::=`, `:::=`, `+=`, `?=`, `!=`)
_MAKEFLAGS_VAR_RE = re.compile(r"([A-Za-z_][A-Za-z0-9_]*)(?::::=|::=|:=|\+=|\?=|!=|=)(.*)\Z", re.S)


def _makeflags_vars() -> dict[str, str]:
    """The variable assignments MAKEFLAGS / GNUMAKEFLAGS carry (`make VAR=x` passes them to sub-makes, and
    build.sh passes an inherited MAKEFLAGS to make): make takes them over the environment and every `?=`
    default. Words are split on unescaped spaces, as make writes them; a flag word (`-j8`,
    `--jobserver-auth=3,4`) is not one."""
    out: dict[str, str] = {}
    for env_key in ("GNUMAKEFLAGS", "MAKEFLAGS"):
        for word in re.split(r"(?<!\\)\s+", os.environ.get(env_key, "")):  # parser-allow: make's escaping
            m = _MAKEFLAGS_VAR_RE.match(word.replace("\\ ", " "))
            if m:
                out[m.group(1)] = m.group(2)
    return out


def _effective_make_vars(
    project: Path | None,
    names: tuple[str, ...],
    *,
    ctx: ReceiptContext | None = None,
) -> dict[str, str] | None:
    """Ask GNU Make for the expanded values of `names` under the actual invocation environment
    (honoring `MAKEFLAGS`, `-e`, recursive `$(VAR)` expansion, and `:=` overrides) in one Make call.
    Returns None when Make fails or times out on an existing Makefile."""
    tool_defaults = {"CC": "clang-19", "AS": "nasm", "LD": "ld.lld-19"}
    valid_names = tuple(n for n in names if re.fullmatch(r"[A-Za-z_][A-Za-z0-9_]*", n))
    if project is None or not (project / "Makefile").is_file():
        overrides = _makeflags_vars()
        out_map: dict[str, str] = {}
        for n in valid_names:
            out_map[n] = overrides.get(n) or os.environ.get(n) or tool_defaults.get(n, "")
        return out_map
    if not valid_names:
        return {}
    # Place $(info ...) inside the target recipe so it runs AFTER Makefile is fully parsed,
    # expanding every variable (including recursive MAKEFLAGS, tab-separated assignments, and
    # -e/--env/--environment-overrides) without shell quoting or Python flag-parsing.
    # A controlled probe variable (`__RECEIPT_ENV_PROBE`) detects GNU Make's effective `-e`
    # environment-override mode regardless of flag spelling so submake-only assigned variables
    # (like `CFLAGS_STAMP` in `src/boot/uefi/Makefile`) are fingerprinted whenever `-e` is active.
    eval_lines = [
        "__RECEIPT_ENV_PROBE := sentinel\n",
        "__receipt_print_vars:\n",
        "\t$(info __RENVMODE__=$(origin __RECEIPT_ENV_PROBE))\n",
    ]
    for n in valid_names:
        eval_lines.append(f"\t$(info __RVAR__{n}=$({n}))\n")
        eval_lines.append(f"\t$(info __RORIG__{n}=$(origin {n}))\n")
    eval_lines.append(
        "\t$(foreach v,$(.VARIABLES),$(if $(filter 2,$(words $(origin $(v)))),"
        "$(info __REXT__$(v)|$(origin $(v))|$($(v))),))\n"
    )
    eval_lines.append("\t@:\n")
    eval_arg = "".join(eval_lines)
    cmd = [
        "env", "__RECEIPT_ENV_PROBE=from_env",
        "make", "-s", "-C", str(project), "-f", "Makefile", "--eval", eval_arg, "__receipt_print_vars",
    ]
    if ctx is not None:
        r = ctx.run_cmd(cmd, timeout=15)
        if r is None or r.returncode != 0:
            return None
        out = r.stdout.decode("utf-8", "replace") if isinstance(r.stdout, bytes) else (r.stdout or "")
    else:
        try:
            r = subprocess.run(cmd, capture_output=True, text=True, timeout=15)
        except Exception:
            return None
        if r.returncode != 0:
            return None
        out = r.stdout or ""
    found: dict[str, str] = {}
    origins: dict[str, str] = {}
    cmd_overrides: dict[str, str] = {}
    env_mode_origin: str | None = None
    env_mode_count = 0
    for line in out.splitlines():
        if line.startswith("__RENVMODE__="):
            env_mode_origin = line.partition("=")[2].strip()
            env_mode_count += 1
        elif line.startswith("__RVAR__"):
            k, sep, v = line[8:].partition("=")
            if sep and k in valid_names:
                found[k] = v.strip()
        elif line.startswith("__RORIG__"):
            k, sep, v = line[9:].partition("=")
            if sep and k in valid_names:
                origins[k] = v.strip()
        elif line.startswith("__REXT__"):
            rest = line[8:]
            vname, sep1, after = rest.partition("|")
            orig, sep2, val = after.partition("|")
            if sep1 and sep2 and orig.strip() == "command line" and vname not in _MAKE_NOT_CONFIG:
                cmd_overrides[vname] = val.strip()
    # Fail closed unless the controlled probe produced exactly one expected origin (`file` or
    # `environment override`); a command-line assignment to `__RECEIPT_ENV_PROBE` or missing
    # probe output cannot disable environment-override detection.
    if env_mode_count != 1 or env_mode_origin not in ("file", "environment override"):
        return None
    env_override_mode = env_mode_origin == "environment override"
    if env_override_mode:
        found["__env_override_mode__"] = "1"
    for n in valid_names:
        if n in tool_defaults and not found.get(n):
            # Only apply default when Make reports the tool is undefined; an explicitly empty
            # override (environment, command line, file, override) stays "" so callers fail closed.
            if origins.get(n) == "undefined":
                found[n] = tool_defaults[n]
            else:
                found[n] = ""
        else:
            found.setdefault(n, "")
        if origins.get(n) == "environment override" or (env_override_mode and n in os.environ):
            found[f"__env_override__{n}"] = os.environ.get(n, found[n])
    for vname, val in cmd_overrides.items():
        found[f"__cmd_override__{vname}"] = val
    return found


def _effective_make_tools(project: Path | None, *, ctx: ReceiptContext | None = None) -> dict[str, str] | None:
    return _effective_make_vars(project, ("CC", "AS", "LD"), ctx=ctx)


def _has_external_make_ref(
    seed_names: set[str],
    overrides: dict[str, str],
) -> bool:
    """Return True if inherited `MAKEFLAGS`/`GNUMAKEFLAGS` or any externally supplied Make variable
    in `seed_names` contains `$`. Any external `$` expression can expand differently across
    targets or recursive submakes (e.g. `src/boot/uefi/Makefile` overriding `OUTDIR` or
    `MAKELEVEL`), so `build_config()` fails closed before parsing assignments."""
    for env_key in ("MAKEFLAGS", "GNUMAKEFLAGS"):
        if "$" in os.environ.get(env_key, ""):
            return True
    for name in seed_names:
        for raw_val in (os.environ.get(name), overrides.get(name)):
            if raw_val is not None and "$" in raw_val:
                return True
    return False


def build_config(project: Path, *, ctx: ReceiptContext | None = None) -> str | None:
    """The build configuration the file inventory cannot see. Queries GNU Make in one shot for the
    expanded values of every Makefile knob, MAKEFLAGS override, environment-overridden assigned
    variable (for `MAKEFLAGS=-e`), and effective compiler/assembler/linker/flag variables under
    the actual invocation environment, plus signing key presence and certificate hash.
    Fails closed (returns None) when the Makefile cannot be read, Make cannot evaluate it, a
    required tool (CC/AS/LD) is explicitly empty, or an external definition contains a `$`
    reference whose target- or submake-dependent expansion cannot be proven identical."""
    inv = _make_var_inventory(project)
    if inv is None:
        return None
    knobs, assigned = inv
    overrides = _makeflags_vars()
    env_assigned = assigned & set(os.environ)
    seed = (
        set(knobs)
        | _MAKE_EFFECTIVE_FLAG_VARS
        | (set(overrides) - _MAKE_NOT_CONFIG)
        | env_assigned
    )
    if _has_external_make_ref(seed, overrides):
        return None
    all_names = tuple(sorted(seed))
    expanded = ctx.make_vars(all_names) if ctx is not None else _effective_make_vars(project, all_names)
    if expanded is None:
        return None
    # Fail closed if any required tool (CC, AS, LD) evaluated to empty on an existing Makefile.
    if (project / "Makefile").is_file():
        for req_tool in ("CC", "AS", "LD"):
            if not expanded.get(req_tool):
                return None

    parts = [f"{name}={expanded.get(name, '')}" for name in all_names]
    # Include GNU Make's own `command line` and `environment override` origins so any external
    # override (space- or tab-separated MAKEFLAGS, `-e`, `--env`, `--environment-overrides`)
    # whose value matches the parent Makefile's default still differs when a submake defaults
    # differently (e.g. `src/boot/uefi/Makefile`'s `OBJCOPY := objcopy`).
    for key in sorted(expanded):
        if key.startswith(("__cmd_override__", "__env_override__", "__env_override_mode__")):
            parts.append(f"{key}={expanded[key]}")
    parts.append(
        f"effective_CC={expanded.get('CC', 'clang-19')} "
        f"effective_AS={expanded.get('AS', 'nasm')} "
        f"effective_LD={expanded.get('LD', 'ld.lld-19')}"
    )
    mok_key = expanded.get("MOK_KEY") if "MOK_KEY" in knobs else "keys/MOK.key"
    mok_crt = expanded.get("MOK_CRT") if "MOK_CRT" in knobs else "keys/MOK.cer"
    key = project / (mok_key or "keys/MOK.key")
    crt = project / (mok_crt or "keys/MOK.cer")
    try:
        crt_hash = hashlib.sha256(crt.read_bytes()).hexdigest()
    except OSError:
        crt_hash = "none"
    parts.append(f"key={'present' if key.is_file() else 'absent'} crt={crt_hash}")
    return "\n".join(parts)


def build_input_key(project: Path, *, ctx: ReceiptContext | None = None) -> str | None:
    """Content fingerprint of everything building the image reads: the working-tree content of the build
    input paths and of every product- and boot-tier path outside them (verify_tier: the packers, the
    installed test manifests, the ESP staging and signing scripts, the keys, the shim), and the build
    configuration (build_config). Staging a file does not change it; an edit, an addition or a deletion
    does. None on git or classifier failure (callers fail toward 'no receipt', never toward a false pass)."""
    vt = _classifier()
    if vt is None:
        return None
    blobs = _worktree_blob_map(project, lambda n: _in_build_inputs(n) or _image_tier(vt, n), ctx=ctx)
    if blobs is None:
        return None
    config = build_config(project, ctx=ctx)
    if config is None:
        return None
    h = hashlib.sha256()
    h.update(config.encode())
    for path in sorted(blobs):
        h.update(f"\n{path}\x00{blobs[path]}".encode())
    return h.hexdigest()


def _toolchain_cmds(project: Path | None = None, *, ctx: ReceiptContext | None = None) -> list[list[str]] | None:
    """Resolve the active compiler, assembler, and linker executables from Make under the current
    invocation environment so alternate compilers/assemblers bind to their own version banners.
    Returns None (fail closed) when Make fails or a required tool is explicitly empty on an existing Makefile."""
    has_makefile = project is not None and (project / "Makefile").is_file()
    tools = ctx.make_tools() if ctx is not None else _effective_make_tools(project)
    if tools is None:
        if has_makefile:
            return None
        tools = {"CC": "clang-19", "AS": "nasm", "LD": "ld.lld-19"}
    if has_makefile and any(not tools.get(t) for t in ("CC", "AS", "LD")):
        return None
    return [
        [tools.get("CC") or "clang-19", "--version"],
        [tools.get("AS") or "nasm", "--version"],
        [tools.get("LD") or "ld.lld-19", "--version"],
    ]


def toolchain_key(project: Path | None = None, *, ctx: ReceiptContext | None = None) -> str | None:
    """Fingerprint of the toolchain version banners. A missing tool hashes as
    its absence -- receipt comparisons still work, they just bind to 'absent'.
    When `ctx` is bounded by a deadline and times out, or required tools are empty on an
    existing Makefile, returns None (indeterminate / fail closed)."""
    cmds = _toolchain_cmds(project, ctx=ctx)
    if cmds is None:
        return None
    h = hashlib.sha256()
    for cmd in cmds:
        if ctx is not None:
            r = ctx.run_cmd(cmd, timeout=15)
            if ctx.timed_out:
                return None
            if r is None:
                h.update((cmd[0] + ":absent").encode())
                continue
            raw = r.stdout or r.stderr
            text = raw.decode("utf-8", "replace") if isinstance(raw, bytes) else (raw or "")
            first = text.splitlines()
            h.update((cmd[0] + ":" + (first[0] if first else "")).encode())
            continue
        try:
            r = subprocess.run(cmd, capture_output=True, timeout=15)
            first = (r.stdout or r.stderr).decode("utf-8", "replace").splitlines()
            h.update((cmd[0] + ":" + (first[0] if first else "")).encode())
        except Exception:
            h.update((cmd[0] + ":absent").encode())
    return h.hexdigest()


# Built artifacts a smoke test actually boots. The smoke receipt binds to their
# CONTENT (not just the build inputs) so a stale image can never pass as green.
# The built artifacts the smoke disk is assembled from (Makefile SYSTEM_DISK). The disk itself is left out on
# purpose: every boot writes to it (test.sh and test-smoke.sh boot it as a writable drive), so its bytes
# change after the smoke that recorded them and a receipt bound to it would never be valid again.
IMAGE_PATHS = ["build/kernel.exe", "build/tools/BOOTX64.EFI"]
# Markers that prove a green boot-to-userspace (test-smoke.sh success condition).
SMOKE_MARKERS_DEFAULT = "Boot complete;C:\\>"


def image_key(project: Path) -> str:
    """Fingerprint of the built image artifacts. 'no-image' when none exist."""
    h = hashlib.sha256()
    found = False
    for rel in IMAGE_PATHS:
        p = project / rel
        try:
            data = p.read_bytes()
        except OSError:
            continue
        found = True
        h.update(rel.encode())
        h.update(hashlib.sha256(data).digest())
    return h.hexdigest() if found else "no-image"


def receipt_path(project: Path) -> Path:
    return project / "build" / "build-receipt.json"


def record_build(project: Path, expect: str | None = None, *, ctx: ReceiptContext | None = None) -> int:
    """Record a green build. `expect` is the key `receipts.py key` printed before the build read its inputs
    (build.sh passes it): an input saved while the build ran means the image holds other bytes than the
    tree, so nothing is recorded."""
    local_ctx = ctx if ctx is not None else ReceiptContext(project)
    key = local_ctx.build_input_key()
    if key is None:
        print("receipts: git unavailable, build receipt not recorded",
              file=sys.stderr)
        return 1
    if expect is not None and expect != key:
        print("receipts: an image input changed while the build ran; build receipt not recorded",
              file=sys.stderr)
        return 1
    tc = local_ctx.toolchain_key()
    if tc is None:
        print("receipts: toolchain probe failed, build receipt not recorded",
              file=sys.stderr)
        return 1
    rp = receipt_path(project)
    rp.parent.mkdir(parents=True, exist_ok=True)
    rp.write_text(json.dumps({
        "build_input_key": key,
        "toolchain_key": tc,
        "epoch": int(time.time()),
    }))
    print(f"build receipt recorded ({key[:12]})")
    return 0


def check_build(project: Path, *, ctx: ReceiptContext | None = None) -> tuple[bool, str]:
    """(valid, reason). Valid iff a receipt exists and both fingerprints
    match the CURRENT tree/toolchain -- age is irrelevant by design."""
    rp = receipt_path(project)
    try:
        rec = json.loads(rp.read_text())
    except (OSError, ValueError):
        return False, "no build receipt (build/build-receipt.json missing or unreadable)"
    local_ctx = ctx if ctx is not None else ReceiptContext(project)
    key = local_ctx.build_input_key()
    if key is None:
        return False, "git unavailable for fingerprinting"
    if rec.get("build_input_key") != key:
        return False, "build inputs changed since the receipted build"
    tc = local_ctx.toolchain_key()
    if tc is None:
        return False, "toolchain probe timed out"
    if rec.get("toolchain_key") != tc:
        return False, "toolchain changed since the receipted build"
    return True, f"receipt matches current build inputs ({key[:12]})"


def suite_receipts_path(project: Path) -> Path:
    # Outside build/, which `build.sh clean` removes: the receipt is bound to the build inputs and the image,
    # so a clean rebuild of the same inputs keeps it valid, and the smoke leg's clean must not erase it.
    return project / ".claude" / "state" / "suite-receipts.json"


def record_suite(project: Path, suite: str, booted: str | None = None) -> int:
    """Record a GREEN run of one test suite (e.g. mm, ob, exec) bound to the
    build-input + toolchain fingerprints. Enables targeted fix-loop
    verification: re-running an owning suite over unchanged content is free.
    `booted` is the build key `receipts.py snapshot` printed when the image was chosen to boot: the receipt
    names what ran, and a tree edited since then simply fails check-suite. Without it, the build receipt
    must still match the tree and the current key is recorded."""
    if booted is not None:
        key = booted
    else:
        built, why = check_build(project)
        if not built:
            print(f"receipts: the image the suite booted does not match the current tree ({why}); "
                  "suite receipt not recorded", file=sys.stderr)
            return 1
        key = build_input_key(project)
        if key is None:
            print("receipts: git unavailable, suite receipt not recorded", file=sys.stderr)
            return 1
    p = suite_receipts_path(project)
    try:
        data = json.loads(p.read_text())
    except (OSError, ValueError):
        data = {}
    data[suite] = {"build_input_key": key, "toolchain_key": toolchain_key(project),
                   "epoch": int(time.time())}
    p.parent.mkdir(parents=True, exist_ok=True)
    p.write_text(json.dumps(data))
    print(f"suite receipt recorded: {suite} ({key[:12]})")
    return 0


def check_suite(project: Path, suite: str, *, ctx: ReceiptContext | None = None) -> tuple[bool, str]:
    try:
        rec = json.loads(suite_receipts_path(project).read_text()).get(suite)
    except (OSError, ValueError):
        rec = None
    if not rec:
        return False, f"no receipt for suite {suite}"
    key = ctx.build_input_key() if ctx is not None else build_input_key(project)
    if key is None:
        return False, "git unavailable for fingerprinting"
    if rec.get("build_input_key") != key:
        return False, "build inputs changed since the receipted suite run"
    tc = ctx.toolchain_key() if ctx is not None else toolchain_key(project)
    if tc is None:
        return False, "toolchain probe timed out"
    if rec.get("toolchain_key") != tc:
        return False, "toolchain changed since the receipted suite run"
    return True, f"suite {suite} green over current inputs ({key[:12]})"


def _in_build_inputs(path: str) -> bool:
    return any(path == p or path.startswith(p.rstrip("/") + "/") for p in BUILD_INPUT_PATHS)


def _classifier():
    """scripts/overnight/verify_tier.py beside this file, or None when it cannot load."""
    try:
        here = str(Path(__file__).resolve().parent)
        if here not in sys.path:
            sys.path.insert(0, here)
        import verify_tier
        return verify_tier
    except Exception:
        return None


def _image_tier(vt, path: str) -> bool:
    """The product and boot tiers are what building and booting the image read (the packers, the installed
    test manifests, the boot scripts, the keys, every path no rule names)."""
    return vt.tier_of(path) in ("product", "boot")


def smoke_input_member(path: str) -> bool:
    """Whether the build (and so the smoke) receipt fingerprints `path`: a build input, or a path verify_tier
    puts in the product or boot tier. A classifier that cannot load counts every path."""
    vt = _classifier()
    return _in_build_inputs(path) or vt is None or _image_tier(vt, path)



def smoke_receipt_path(project: Path) -> Path:
    return project / "build" / "smoke-receipt.json"


def record_smoke(project: Path, markers: str = SMOKE_MARKERS_DEFAULT,
                 booted: tuple[str, str] | None = None) -> int:
    """Record a GREEN smoke run bound to build inputs + toolchain + the built
    IMAGE bytes + the success markers. Stronger than a suite receipt: it also
    invalidates when the image changes, even if the tracked inputs somehow did
    not (a rebuilt or partially-clobbered image).
    `booted` is the (build key, image key) `receipts.py snapshot` printed when the image was chosen to boot:
    the receipt names what booted, so a source saved or an image rebuilt while the guest ran simply fails
    check-smoke. Without it, the build receipt must still match the tree and the current image is
    recorded."""
    if booted is not None:
        key, img = booted
    else:
        built, why = check_build(project)
        if not built:
            print(f"receipts: the booted image does not match the current tree ({why}); "
                  "smoke receipt not recorded", file=sys.stderr)
            return 1
        key = build_input_key(project)
        if key is None:
            print("receipts: git unavailable, smoke receipt not recorded", file=sys.stderr)
            return 1
        img = image_key(project)
    rp = smoke_receipt_path(project)
    rp.parent.mkdir(parents=True, exist_ok=True)
    rp.write_text(json.dumps({
        "build_input_key": key, "toolchain_key": toolchain_key(project),
        "image_key": img, "markers": markers, "epoch": int(time.time())}))
    print(f"smoke receipt recorded ({key[:12]}, image {img[:12]})")
    return 0


_ANSI_RE = re.compile(r"\x1b\[[0-9;]*m")
_SCOPE_RE = re.compile(r"TEST-SCOPE: suite=(\S+) kernel=(\S+) utest=(\S+)$")


def _scope_lines(log_text: str) -> list:
    found = []
    for line in log_text.splitlines():
        if "TEST-SCOPE: " not in line:
            continue
        line = _ANSI_RE.sub("", line).strip()
        at = line.find("TEST-SCOPE: ")
        if at >= 0:
            found.append(_SCOPE_RE.search(line[at:]))
    return found


def launcher_announced(log_text: str) -> bool:
    """Whether the guest said it will run the user-mode launcher: a TEST-SCOPE line with utest=all or
    utest=filtered. The launcher opens its frame before it applies a filter, so either selection owes a
    completed framed run, even one whose filter matches nothing. The line is logged before the kernel
    sweep, so it is in the log by the time the kernel summary is."""
    return any(m is not None and m.group(3) in ("all", "filtered") for m in _scope_lines(log_text))


def launcher_announced_file(path: Path) -> bool:
    """Stream `path` line by line and return True as soon as a TEST-SCOPE line announces the launcher,
    avoiding decoding or regex-scanning the entire serial log."""
    with open(path, "rb") as fh:
        for raw in fh:
            if b"TEST-SCOPE: " not in raw:
                continue
            line = _ANSI_RE.sub("", raw.decode("utf-8", "replace")).strip()
            at = line.find("TEST-SCOPE: ")
            if at >= 0:
                m = _SCOPE_RE.search(line[at:])
                if m is not None and m.group(3) in ("all", "filtered"):
                    return True
    return False


def launcher_missing(log_text: str, launcher_completed: bool) -> bool:
    """Whether the guest announced the launcher and the runner saw no completed framed launcher run: the
    user-mode half never ran, which fails the run rather than passing it as kernel-only. A log with no
    scope line (an older image) asks nothing."""
    return not launcher_completed and launcher_announced(log_text)


def suite_scope(log_text: str, launcher_completed: bool) -> str | None:
    """The name a suite receipt carries, from the guest's own statement of what it ran: the one TEST-SCOPE
    line the kernel logs once boot.conf is parsed and every skip knob applied (test_runner_announce_scope).
    The suite it names when both the kernel sweep and the whole user-mode launcher ran, which needs the
    runner's own verdict that the launcher completed a framed run too: the line is logged before the
    launcher starts, and a launcher that returns early (no readable C:) opens no frame. None for a run that
    skipped a half, filtered the launcher or whose launcher did not complete, and for a log with no such
    line or more than one."""
    found = _scope_lines(log_text)
    if len(found) != 1 or found[0] is None:
        return None
    suite, kernel, utest = found[0].groups()
    return suite if kernel == "run" and utest == "all" and launcher_completed else None


def snapshot(project: Path, *, include_image: bool = True,
             ctx: ReceiptContext | None = None) -> tuple[str, str] | None:
    """(build key, image key) of the build in build/ when its receipt still matches the tree, else None.
    A runner takes it when it chooses the image to boot and hands it to record-suite or record-smoke, so the
    receipt names what booted rather than what the tree holds when the guest finishes. When `include_image`
    is False, skips hashing build/kernel.exe and BOOTX64.EFI and returns (key, "")."""
    built, _ = check_build(project, ctx=ctx)
    if not built:
        return None
    try:
        key = json.loads(receipt_path(project).read_text()).get("build_input_key")
    except (OSError, ValueError):
        return None  # fail-direction: no snapshot, so the runner records no receipt
    if not isinstance(key, str) or not key:
        return None
    if not include_image:
        return key, ""
    img = ctx.image_key() if ctx is not None else image_key(project)
    return key, img


def check_smoke(project: Path, markers: str = SMOKE_MARKERS_DEFAULT,
                *, ctx: ReceiptContext | None = None) -> tuple[bool, str]:
    """(valid, reason). Valid iff build inputs, toolchain, built image, AND the
    expected markers all match the receipt -- age irrelevant by design."""
    try:
        rec = json.loads(smoke_receipt_path(project).read_text())
    except (OSError, ValueError):
        return False, "no smoke receipt (record with receipts.py record-smoke .)"
    key = ctx.build_input_key() if ctx is not None else build_input_key(project)
    if key is None:
        return False, "git unavailable for fingerprinting"
    if rec.get("build_input_key") != key:
        return False, "build inputs changed since the receipted smoke"
    tc = ctx.toolchain_key() if ctx is not None else toolchain_key(project)
    if tc is None:
        return False, "toolchain probe timed out"
    if rec.get("toolchain_key") != tc:
        return False, "toolchain changed since the receipted smoke"
    img = ctx.image_key() if ctx is not None else image_key(project)
    if rec.get("image_key") != img:
        return False, "built image changed since the receipted smoke"
    if markers and rec.get("markers") != markers:
        return False, "expected smoke markers differ from the receipt"
    return True, f"smoke green over current inputs+image ({key[:12]})"


J1_LABELS = ("j1-build", "j1-test", "j1-smoke")


def j1_verdict_problem(project: Path, key: str | None = None) -> str | None:
    """Why the J1 chain does not prove this tree green, or None if it does: every leg finished with exit 0
    over the build inputs `key` (default: the current ones), smoke last. Which image smoke booted is the
    smoke receipt's to say, not the verdict's."""
    if key is None:
        key = build_input_key(project)
    last_epoch = 0
    for label in J1_LABELS:
        try:
            v = json.loads(
                (project / f".claude/state/artifact-verdicts/{label}.json").read_text())
        except (OSError, ValueError):
            v = None  # fail-direction: no record refuses just below
        if not isinstance(v, dict):
            return f"no {label} verdict; run the J1 chain through run-artifact.sh"
        if v.get("state") != "complete":
            return f"{label} has not finished"
        if v.get("exit") != 0:
            return f"{label} exited {v.get('exit')}; stop at the first non-zero verdict"
        if key is None or v.get("build_input_key") != key:
            return f"{label} ran over different build inputs; re-run the J1 chain"
        if v.get("start_input_key") != key:
            return f"an image input changed while {label} ran; re-run the J1 chain"
        if int(v.get("epoch") or 0) < last_epoch:
            return f"{label} finished before the leg it follows; run smoke last"
        last_epoch = int(v.get("epoch") or 0)
    return None


def record_rollover(project: Path) -> int:
    """J1: record the FULL rollover receipt set (build + suite 'all' + smoke) over
    the CURRENT tree/image in ONE shot, so all three bind to the same final state.

    The rollover receipt cascade is order-sensitive: the smoke receipt binds to the
    built IMAGE, and running the full suite AFTER smoke rebuilds the image, which
    re-stales the smoke receipt. Discovering that reactively cost the 2026-07-14
    canary ~3 refuse-fix-refuse rollover attempts. Contract: run build -> test
    (suite all) -> smoke with SMOKE LAST (no rebuild after it), THEN call this
    once. Returns nonzero if any leg's receipt could not be recorded.

    READS THE VERDICTS FIRST (v22, 2026-11-07). The receipts bind to inputs and
    take no result, so `FAIL: 1 of 35938` was followed by `rollover receipt set
    recorded` and `rollover VERIFIED`, with main carrying the failure."""
    # The legs' own receipts are the evidence: build.sh records the build it made, test.sh the suite and
    # test-smoke.sh the smoke, each naming what it built or booted when it chose the image. The rollover
    # writes none of them (a receipt written here would name what the tree holds now, not what ran); it
    # requires each to match the current tree and image, after the verdicts say every leg passed.
    ctx = ReceiptContext(project)
    key = ctx.build_input_key()
    why = "build inputs unreadable" if key is None else j1_verdict_problem(project, key)
    if why:
        print(f"rollover receipt set NOT recorded: {why}", file=sys.stderr)
        return 1
    for name, checker in (
        ("build", lambda: check_build(project, ctx=ctx)),
        ("suite all", lambda: check_suite(project, "all", ctx=ctx)),
        ("smoke", lambda: check_smoke(project, ctx=ctx)),
    ):
        ok, reason = checker()
        if not ok:
            print(f"rollover receipt set NOT recorded: the {name} receipt does not cover this tree ({reason}); "
                  "re-run the J1 chain", file=sys.stderr)
            return 1
    print("rollover receipt set verified (build + suite all + smoke)")
    return 0


def main(argv: list[str]) -> int:
    verbs = ("key", "begin-build", "snapshot", "suite-scope", "launcher-check", "launcher-announced",
             "record-build", "check-build",
             "record-suite", "check-suite",
             "record-smoke", "check-smoke", "record-rollover")
    if len(argv) < 2 or argv[0] not in verbs:
        print("usage: receipts.py key|begin-build PROJECT_DIR | record-build PROJECT_DIR [--expect KEY] | "
              "check-build PROJECT_DIR | "
              "snapshot PROJECT_DIR | suite-scope GUEST_LOG LAUNCHER_COMPLETED(0|1) | "
              "launcher-check GUEST_LOG LAUNCHER_COMPLETED(0|1) | "
              "launcher-announced GUEST_LOG (0 announced, 1 not, 3 unreadable) | "
              "record-suite PROJECT_DIR SUITE [--booted KEY] | "
              "check-suite PROJECT_DIR SUITE | record-smoke PROJECT_DIR [--booted KEY IMAGE] | "
              "check-smoke PROJECT_DIR | "
              "record-rollover PROJECT_DIR", file=sys.stderr)
        return 2
    project = Path(argv[1])
    if argv[0] == "record-rollover":
        return record_rollover(project)
    if argv[0] in ("key", "begin-build"):
        if argv[0] == "begin-build":
            # A build is about to change the outputs: the receipt of the previous image goes first, so a
            # build whose own receipt is refused leaves nothing that names the image it produced.
            try:
                receipt_path(project).unlink()
            except FileNotFoundError:
                pass  # fail-direction: no receipt to withdraw
            except OSError as exc:
                print(f"receipts: cannot withdraw the previous build receipt ({exc})", file=sys.stderr)
                return 3
        key = build_input_key(project)
        if key is None:
            print("receipts: build inputs unreadable", file=sys.stderr)
            return 1
        print(key)
        return 0
    if argv[0] == "record-build":
        expect = argv[3] if len(argv) >= 4 and argv[2] == "--expect" else None
        if len(argv) >= 3 and expect is None:
            print("usage: receipts.py record-build PROJECT_DIR [--expect KEY]", file=sys.stderr)
            return 2
        return record_build(project, expect)
    if argv[0] == "check-build":
        ok, reason = check_build(project)
        print(("VALID: " if ok else "MISS: ") + reason)
        return 0 if ok else 1
    if argv[0] == "launcher-announced":
        if len(argv) != 2:
            print("usage: receipts.py launcher-announced GUEST_LOG", file=sys.stderr)
            return 2
        try:
            return 0 if launcher_announced_file(project) else 1
        except OSError as exc:
            print(f"receipts: cannot read {project} ({exc})", file=sys.stderr)
            return 3  # inconclusive, never "absent": the poll asks again
    if argv[0] == "launcher-check":
        if len(argv) != 3 or argv[2] not in ("0", "1"):
            print("usage: receipts.py launcher-check GUEST_LOG LAUNCHER_COMPLETED(0|1)", file=sys.stderr)
            return 2
        try:
            text = project.read_bytes().decode("utf-8", "replace")
        except OSError as exc:
            print(f"receipts: cannot read {project} ({exc})", file=sys.stderr)
            return 2
        if launcher_missing(text, argv[2] == "1"):
            print("the guest announced the user-mode launcher (TEST-SCOPE utest=all) but no framed launcher run "
                  "completed", file=sys.stderr)
            return 1
        return 0
    if argv[0] == "suite-scope":
        if len(argv) != 3 or argv[2] not in ("0", "1"):
            print("usage: receipts.py suite-scope GUEST_LOG LAUNCHER_COMPLETED(0|1)", file=sys.stderr)
            return 2
        try:
            conf = project.read_bytes().decode("utf-8", "replace")
        except OSError as exc:
            print(f"receipts: cannot read {project} ({exc})", file=sys.stderr)
            return 1
        scope = suite_scope(conf, argv[2] == "1")
        if scope is None:
            return 1
        print(scope)
        return 0
    if argv[0] == "snapshot":
        key_only = len(argv) == 3 and argv[2] == "--key-only"
        if len(argv) > 3 or (len(argv) == 3 and not key_only):
            print("usage: receipts.py snapshot PROJECT_DIR [--key-only]", file=sys.stderr)
            return 2
        snap = snapshot(project, include_image=not key_only)
        if snap is None:
            print("receipts: the build in build/ does not match the tree; no snapshot", file=sys.stderr)
            return 1
        print(snap[0] if key_only else f"{snap[0]} {snap[1]}")
        return 0
    if argv[0] == "record-smoke":
        if len(argv) == 2:
            return record_smoke(project)
        if len(argv) == 5 and argv[2] == "--booted":
            return record_smoke(project, booted=(argv[3], argv[4]))
        print("usage: receipts.py record-smoke PROJECT_DIR [--booted KEY IMAGE]", file=sys.stderr)
        return 2
    if argv[0] == "check-smoke":
        ok, reason = check_smoke(project)
        print(("VALID: " if ok else "MISS: ") + reason)
        return 0 if ok else 1
    if len(argv) < 3:
        print("suite verbs need a SUITE name", file=sys.stderr)
        return 2
    if argv[0] == "record-suite":
        if len(argv) == 3:
            return record_suite(project, argv[2])
        if len(argv) == 5 and argv[3] == "--booted":
            return record_suite(project, argv[2], booted=argv[4])
        print("usage: receipts.py record-suite PROJECT_DIR SUITE [--booted KEY]", file=sys.stderr)
        return 2
    ok, reason = check_suite(project, argv[2])
    print(("VALID: " if ok else "MISS: ") + reason)
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
