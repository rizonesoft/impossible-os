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


def build_input_key(project: Path) -> str | None:
    """Content fingerprint of everything the build reads: the build input paths, and every product-tier path
    outside them (verify_tier: the packers, the installed test manifests), so an image built before such an
    edit is not reused. None on git or classifier failure (callers fail toward 'no receipt', never toward a
    false pass)."""
    product = _tier_files_key(project, ("product",))
    if product is None:
        return None
    head_tree = _git(project, "ls-tree", "-r", "HEAD", "--", *BUILD_INPUT_PATHS)
    diff = _git(project, "diff", "HEAD", "--", *BUILD_INPUT_PATHS)
    untracked = _git(project, "ls-files", "-o", "--exclude-standard", "--",
                     *BUILD_INPUT_PATHS)
    if head_tree is None or diff is None or untracked is None:
        return None
    h = hashlib.sha256()
    h.update(product.encode())
    h.update(head_tree.encode())
    h.update(diff.encode())
    # Untracked build inputs: bind their CONTENT, not just their names, via
    # git hash-object (a new .c file edited after the build must invalidate).
    names = [n for n in untracked.splitlines() if n.strip()]
    h.update("\n".join(names).encode())
    if names:
        try:
            r = subprocess.run(
                ["git", "-C", str(project), "hash-object", "--stdin-paths"],
                input="\n".join(names).encode(), capture_output=True, timeout=120)
            if r.returncode != 0:
                return None
            h.update(r.stdout)
        except Exception:
            return None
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


def record_build(project: Path) -> int:
    key = build_input_key(project)
    if key is None:
        print("receipts: git unavailable, build receipt not recorded",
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


def record_suite(project: Path, suite: str) -> int:
    """Record a GREEN run of one test suite (e.g. mm, ob, exec) bound to the
    current build-input + toolchain fingerprints. Enables targeted fix-loop
    verification: re-running an owning suite over unchanged content is free."""
    key = build_input_key(project)
    if key is None:
        print("receipts: git unavailable, suite receipt not recorded",
              file=sys.stderr)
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
    """Whether a smoke receipt fingerprints `path`: a build input, or a path verify_tier puts in the product
    or boot tier. A classifier that cannot load counts every path."""
    vt = _classifier()
    return _in_build_inputs(path) or vt is None or _image_tier(vt, path)


def _tier_files_key(project: Path, tiers: tuple[str, ...]) -> str | None:
    """Fingerprint of the names and contents of every tracked or untracked (not ignored) file outside the
    build input paths whose verify_tier tier is in `tiers`, so an edit, an addition or a deletion changes
    it. None when git or the classifier cannot answer."""
    vt = _classifier()
    if vt is None:
        return None
    listing = _git(project, "ls-files", "-z", "--cached", "--others", "--exclude-standard")
    if listing is None:
        return None
    names = sorted({n for n in listing.split("\x00")
                    if n and not _in_build_inputs(n) and (project / n).is_file() and vt.tier_of(n) in tiers})
    h = hashlib.sha256("\n".join(names).encode())
    if names:
        try:
            r = subprocess.run(["git", "-C", str(project), "hash-object", "--stdin-paths"],
                               input="\n".join(names).encode(), capture_output=True, timeout=120)
        except Exception:
            return None
        if r.returncode != 0:
            return None
        h.update(r.stdout)
    return h.hexdigest()


def smoke_input_key(project: Path) -> str | None:
    """Content fingerprint of the image inputs the build inputs leave out (product- and boot-tier paths of
    verify_tier: the packers and installed test manifests, the smoke scripts and their helpers, the
    secure-boot keys, the shim and any path no rule names). None when git or the classifier cannot answer
    (callers fail toward 'no receipt')."""
    return _tier_files_key(project, ("product", "boot"))


def smoke_receipt_path(project: Path) -> Path:
    return project / "build" / "smoke-receipt.json"


def record_smoke(project: Path, markers: str = SMOKE_MARKERS_DEFAULT) -> int:
    """Record a GREEN smoke run bound to build inputs + toolchain + the built
    IMAGE bytes + the success markers. Stronger than a suite receipt: it also
    invalidates when the image changes, even if the tracked inputs somehow did
    not (a rebuilt or partially-clobbered image)."""
    key = build_input_key(project)
    if key is None:
        print("receipts: git unavailable, smoke receipt not recorded",
              file=sys.stderr)
        return 1
    smoke_key = smoke_input_key(project)
    if smoke_key is None:
        print("receipts: smoke inputs unreadable, smoke receipt not recorded", file=sys.stderr)
        return 1
    rp = smoke_receipt_path(project)
    rp.parent.mkdir(parents=True, exist_ok=True)
    img = image_key(project)
    rp.write_text(json.dumps({
        "build_input_key": key, "smoke_input_key": smoke_key, "toolchain_key": toolchain_key(),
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
    smoke_key = smoke_input_key(project)
    if smoke_key is None or rec.get("smoke_input_key") != smoke_key:
        return False, ("image inputs (packers, test manifests, boot scripts, keys, shim) changed since the "
                       "receipted smoke")
    if rec.get("toolchain_key") != toolchain_key():
        return False, "toolchain changed since the receipted smoke"
    if rec.get("image_key") != image_key(project):
        return False, "built image changed since the receipted smoke"
    if markers and rec.get("markers") != markers:
        return False, "expected smoke markers differ from the receipt"
    return True, f"smoke green over current inputs+image ({key[:12]})"


J1_LABELS = ("j1-build", "j1-test", "j1-smoke")


def j1_verdict_problem(project: Path) -> str | None:
    """Why the J1 chain does not prove this tree green, or None if it does:
    every leg finished with exit 0 over the current build inputs, smoke last."""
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
        if int(v.get("epoch") or 0) < last_epoch:
            return f"{label} finished before the leg it follows; run smoke last"
        # The inputs alone do not name what booted: a later rebuild or a clobbered
        # image has the same inputs, and recording here would call it smoke-tested.
        if label == "j1-smoke" and v.get("image_key") != image_key(project):
            return "the built image changed after j1-smoke; re-run the J1 chain"
        if label == "j1-smoke" and (v.get("smoke_input_key") is None
                                    or v.get("smoke_input_key") != smoke_input_key(project)):
            return ("an image input (a packer, test manifest, boot script, key or shim) changed after "
                    "j1-smoke; re-run J1")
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
    why = j1_verdict_problem(project)
    if why:
        print(f"rollover receipt set NOT recorded: {why}", file=sys.stderr)
        return 1
    rc = 0
    if record_build(project) != 0:
        rc = 1
    if record_suite(project, "all") != 0:
        rc = 1
    if record_smoke(project) != 0:
        rc = 1
    print("rollover receipt set recorded (build + suite all + smoke) -- run "
          "smoke LAST before this so the image binding stays valid")
    return rc


def main(argv: list[str]) -> int:
    verbs = ("record-build", "check-build", "record-suite", "check-suite",
             "record-smoke", "check-smoke", "record-rollover")
    if len(argv) < 2 or argv[0] not in verbs:
        print("usage: receipts.py record-build|check-build PROJECT_DIR | "
              "record-suite|check-suite PROJECT_DIR SUITE | "
              "record-smoke|check-smoke PROJECT_DIR | "
              "record-rollover PROJECT_DIR", file=sys.stderr)
        return 2
    project = Path(argv[1])
    if argv[0] == "record-rollover":
        return record_rollover(project)
    if argv[0] == "record-build":
        return record_build(project)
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
        return record_suite(project, argv[2])
    ok, reason = check_suite(project, argv[2])
    print(("VALID: " if ok else "MISS: ") + reason)
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
