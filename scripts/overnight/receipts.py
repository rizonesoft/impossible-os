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


def _git(project: Path, *args: str, timeout: int = 60) -> str | None:
    try:
        r = subprocess.run(["git", "-C", str(project), *args],
                           capture_output=True, timeout=timeout)
        return r.stdout.decode("utf-8", "replace") if r.returncode == 0 else None
    except Exception:
        return None


def _worktree_blob_map(project: Path, member) -> dict[str, str] | None:
    """{path: blob sha of its working-tree content} for every tracked or untracked (not ignored) file that
    `member` accepts. An unchanged tracked file takes its index blob; a file that differs from the index or
    is untracked is hashed, so the same bytes give the same map staged or not. A deleted file is absent.
    None when git cannot answer."""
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
        try:
            r = subprocess.run(["git", "-C", str(project), "hash-object", "--stdin-paths"],
                               input="\n".join(present).encode(), capture_output=True, timeout=120)
        except Exception:
            return None
        shas = r.stdout.decode().split()
        if r.returncode != 0 or len(shas) != len(present):
            return None
        blobs.update(zip(present, shas))
    return blobs


_MAKE_DEFAULT_RE = re.compile(r"^([A-Z][A-Z0-9_]*)[ \t]*\?=[ \t]*(.*?)[ \t]*$")  # parser-allow: Makefile `?=` lines
_MAKE_REF_RE = re.compile(r"\$\(([A-Z][A-Z0-9_]*)\)")


def _make_knobs(project: Path) -> dict[str, str | None] | None:
    """{name: default} for every variable the Makefile lets the environment set (`NAME ?= value`). The
    default is the literal value, with `$(OTHER)` references to other knobs resolved; None when the
    Makefile assigns it in more than one branch (its default is then decided by the other knobs, which are
    in the key themselves). None when the Makefile exists but cannot be read."""
    try:
        text = (project / "Makefile").read_text(errors="replace")
    except FileNotFoundError:
        return {}  # fail-direction: no Makefile has no knobs, and nothing builds without one
    except OSError:
        return None
    seen: dict[str, list[str]] = {}
    for line in text.splitlines():
        m = _MAKE_DEFAULT_RE.match(line)
        if m:
            seen.setdefault(m.group(1), []).append(m.group(2))
    return {name: values[0] if len(values) == 1 else None for name, values in seen.items()}


def build_config(project: Path) -> str | None:
    """The build configuration the file inventory cannot see. Every Makefile knob the environment can set
    (the kernel flavor, UBSAN, exception telemetry, ACPICA, the alternate boot layouts, the shim, the disk
    format, the signing key paths: whatever `NAME ?=` lines the Makefile has, so a new knob is covered
    without an edit here), each as the value the build would use; and what the build signs with (whether
    the git-ignored private key exists, never its bytes, and the certificate's hash). None when the
    Makefile cannot be read."""
    knobs = _make_knobs(project)
    if knobs is None:
        return None
    resolved: dict[str, str] = {}

    def value(name: str, depth: int = 0) -> str:
        if name in resolved:
            return resolved[name]
        got = os.environ.get(name)
        if got is None:
            default = knobs.get(name)
            if default is None or depth > 8:
                got = "<branch default>"
            else:
                got = _MAKE_REF_RE.sub(lambda m: value(m.group(1), depth + 1) if m.group(1) in knobs
                                       else m.group(0), default)
        resolved[name] = got
        return got

    parts = [f"{name}={value(name)}" for name in sorted(knobs)]
    key = project / value("MOK_KEY") if "MOK_KEY" in knobs else project / "keys/MOK.key"
    crt = project / value("MOK_CRT") if "MOK_CRT" in knobs else project / "keys/MOK.cer"
    try:
        crt_hash = hashlib.sha256(crt.read_bytes()).hexdigest()
    except OSError:
        crt_hash = "none"
    parts.append(f"key={'present' if key.is_file() else 'absent'} crt={crt_hash}")
    return "\n".join(parts)


def build_input_key(project: Path) -> str | None:
    """Content fingerprint of everything building the image reads: the working-tree content of the build
    input paths and of every product- and boot-tier path outside them (verify_tier: the packers, the
    installed test manifests, the ESP staging and signing scripts, the keys, the shim), and the build
    configuration (build_config). Staging a file does not change it; an edit, an addition or a deletion
    does. None on git or classifier failure (callers fail toward 'no receipt', never toward a false pass)."""
    vt = _classifier()
    if vt is None:
        return None
    blobs = _worktree_blob_map(project, lambda n: _in_build_inputs(n) or _image_tier(vt, n))
    if blobs is None:
        return None
    config = build_config(project)
    if config is None:
        return None
    h = hashlib.sha256()
    h.update(config.encode())
    for path in sorted(blobs):
        h.update(f"\n{path}\x00{blobs[path]}".encode())
    return h.hexdigest()


def toolchain_key() -> str:
    """Fingerprint of the toolchain version banners. A missing tool hashes as
    its absence -- receipt comparisons still work, they just bind to 'absent'."""
    h = hashlib.sha256()
    for cmd in TOOLCHAIN_CMDS:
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


def record_build(project: Path, expect: str | None = None) -> int:
    """Record a green build. `expect` is the key `receipts.py key` printed before the build read its inputs
    (build.sh passes it): an input saved while the build ran means the image holds other bytes than the
    tree, so nothing is recorded."""
    key = build_input_key(project)
    if key is None:
        print("receipts: git unavailable, build receipt not recorded",
              file=sys.stderr)
        return 1
    if expect is not None and expect != key:
        print("receipts: an image input changed while the build ran; build receipt not recorded",
              file=sys.stderr)
        return 1
    rp = receipt_path(project)
    rp.parent.mkdir(parents=True, exist_ok=True)
    rp.write_text(json.dumps({
        "build_input_key": key,
        "toolchain_key": toolchain_key(),
        "epoch": int(time.time()),
    }))
    print(f"build receipt recorded ({key[:12]})")
    return 0


def check_build(project: Path) -> tuple[bool, str]:
    """(valid, reason). Valid iff a receipt exists and both fingerprints
    match the CURRENT tree/toolchain -- age is irrelevant by design."""
    rp = receipt_path(project)
    try:
        rec = json.loads(rp.read_text())
    except (OSError, ValueError):
        return False, "no build receipt (build/build-receipt.json missing or unreadable)"
    key = build_input_key(project)
    if key is None:
        return False, "git unavailable for fingerprinting"
    if rec.get("build_input_key") != key:
        return False, "build inputs changed since the receipted build"
    if rec.get("toolchain_key") != toolchain_key():
        return False, "toolchain changed since the receipted build"
    return True, f"receipt matches current build inputs ({key[:12]})"


def suite_receipts_path(project: Path) -> Path:
    return project / "build" / "suite-receipts.json"


def record_suite(project: Path, suite: str, expect: str | None = None) -> int:
    """Record a GREEN run of one test suite (e.g. mm, ob, exec) bound to the
    current build-input + toolchain fingerprints. Enables targeted fix-loop
    verification: re-running an owning suite over unchanged content is free.
    `expect` is the key the suite was validated over (the rollover passes it)."""
    key = build_input_key(project)
    if key is None:
        print("receipts: git unavailable, suite receipt not recorded",
              file=sys.stderr)
        return 1
    if expect is not None and expect != key:
        print("receipts: an image input changed after the suite started; suite receipt not recorded",
              file=sys.stderr)
        return 1
    built, why = check_build(project)
    if not built:
        print(f"receipts: the image the suite booted does not match the current tree ({why}); "
              "suite receipt not recorded", file=sys.stderr)
        return 1
    p = suite_receipts_path(project)
    try:
        data = json.loads(p.read_text())
    except (OSError, ValueError):
        data = {}
    data[suite] = {"build_input_key": key, "toolchain_key": toolchain_key(),
                   "epoch": int(time.time())}
    p.parent.mkdir(parents=True, exist_ok=True)
    p.write_text(json.dumps(data))
    print(f"suite receipt recorded: {suite} ({key[:12]})")
    return 0


def check_suite(project: Path, suite: str) -> tuple[bool, str]:
    try:
        rec = json.loads(suite_receipts_path(project).read_text()).get(suite)
    except (OSError, ValueError):
        rec = None
    if not rec:
        return False, f"no receipt for suite {suite}"
    key = build_input_key(project)
    if key is None:
        return False, "git unavailable for fingerprinting"
    if rec.get("build_input_key") != key:
        return False, "build inputs changed since the receipted suite run"
    if rec.get("toolchain_key") != toolchain_key():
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


def record_smoke(project: Path, markers: str = SMOKE_MARKERS_DEFAULT, expect: str | None = None,
                 expect_image: str | None = None) -> int:
    """Record a GREEN smoke run bound to build inputs + toolchain + the built
    IMAGE bytes + the success markers. Stronger than a suite receipt: it also
    invalidates when the image changes, even if the tracked inputs somehow did
    not (a rebuilt or partially-clobbered image)."""
    key = build_input_key(project)
    if key is None:
        print("receipts: git unavailable, smoke receipt not recorded",
              file=sys.stderr)
        return 1
    # The build receipt is written when the image is built, before it boots: an input edited since, a
    # save while the guest was running included, means the image that booted is not the tree recorded here.
    if expect is not None and expect != key:
        print("receipts: an image input changed after the smoke was validated; smoke receipt not recorded",
              file=sys.stderr)
        return 1
    built, why = check_build(project)
    if not built:
        print(f"receipts: the booted image does not match the current tree ({why}); "
              "smoke receipt not recorded", file=sys.stderr)
        return 1
    img = image_key(project)
    if expect_image is not None and expect_image != img:
        print("receipts: the built image changed after the smoke was validated; smoke receipt not recorded",
              file=sys.stderr)
        return 1
    rp = smoke_receipt_path(project)
    rp.parent.mkdir(parents=True, exist_ok=True)
    rp.write_text(json.dumps({
        "build_input_key": key, "toolchain_key": toolchain_key(),
        "image_key": img, "markers": markers, "epoch": int(time.time())}))
    print(f"smoke receipt recorded ({key[:12]}, image {img[:12]})")
    return 0


def check_smoke(project: Path, markers: str = SMOKE_MARKERS_DEFAULT
                ) -> tuple[bool, str]:
    """(valid, reason). Valid iff build inputs, toolchain, built image, AND the
    expected markers all match the receipt -- age irrelevant by design."""
    try:
        rec = json.loads(smoke_receipt_path(project).read_text())
    except (OSError, ValueError):
        return False, "no smoke receipt (record with receipts.py record-smoke .)"
    key = build_input_key(project)
    if key is None:
        return False, "git unavailable for fingerprinting"
    if rec.get("build_input_key") != key:
        return False, "build inputs changed since the receipted smoke"
    if rec.get("toolchain_key") != toolchain_key():
        return False, "toolchain changed since the receipted smoke"
    if rec.get("image_key") != image_key(project):
        return False, "built image changed since the receipted smoke"
    if markers and rec.get("markers") != markers:
        return False, "expected smoke markers differ from the receipt"
    return True, f"smoke green over current inputs+image ({key[:12]})"


J1_LABELS = ("j1-build", "j1-test", "j1-smoke")


def j1_verdict_problem(project: Path, key: str | None = None, image: str | None = None) -> str | None:
    """Why the J1 chain does not prove this tree green, or None if it does: every leg finished with exit 0
    over the build inputs `key` and smoke booted the image `image` (defaults: the current ones), smoke last."""
    if key is None:
        key = build_input_key(project)
    if image is None:
        image = image_key(project)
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
        # The inputs alone do not name what booted: a later rebuild or a clobbered
        # image has the same inputs, and recording here would call it smoke-tested.
        if label == "j1-smoke" and v.get("image_key") != image:
            return "the built image changed after j1-smoke; re-run the J1 chain"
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
    # One key, sampled once: the legs are validated over it and every receipt is written only while the
    # tree still has it, so an edit between validation and publication cannot be receipted.
    key = build_input_key(project)
    image = image_key(project)
    why = "build inputs unreadable" if key is None else j1_verdict_problem(project, key, image)
    if why:
        print(f"rollover receipt set NOT recorded: {why}", file=sys.stderr)
        return 1
    rc = 0
    if record_build(project, expect=key) != 0:
        rc = 1
    if record_suite(project, "all", expect=key) != 0:
        rc = 1
    if record_smoke(project, expect=key, expect_image=image) != 0:
        rc = 1
    print("rollover receipt set recorded (build + suite all + smoke) -- run "
          "smoke LAST before this so the image binding stays valid")
    return rc


def main(argv: list[str]) -> int:
    verbs = ("key", "begin-build", "record-build", "check-build", "record-suite", "check-suite",
             "record-smoke", "check-smoke", "record-rollover")
    if len(argv) < 2 or argv[0] not in verbs:
        print("usage: receipts.py key|begin-build PROJECT_DIR | record-build PROJECT_DIR [--expect KEY] | "
              "check-build PROJECT_DIR | "
              "record-suite PROJECT_DIR SUITE [--expect KEY] | check-suite PROJECT_DIR SUITE | "
              "record-smoke|check-smoke PROJECT_DIR | "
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
    if argv[0] == "record-smoke":
        return record_smoke(project)
    if argv[0] == "check-smoke":
        ok, reason = check_smoke(project)
        print(("VALID: " if ok else "MISS: ") + reason)
        return 0 if ok else 1
    if len(argv) < 3:
        print("suite verbs need a SUITE name", file=sys.stderr)
        return 2
    if argv[0] == "record-suite":
        expect = argv[4] if len(argv) >= 5 and argv[3] == "--expect" else None
        if len(argv) >= 4 and expect is None:
            print("usage: receipts.py record-suite PROJECT_DIR SUITE [--expect KEY]", file=sys.stderr)
            return 2
        return record_suite(project, argv[2], expect)
    ok, reason = check_suite(project, argv[2])
    print(("VALID: " if ok else "MISS: ") + reason)
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
