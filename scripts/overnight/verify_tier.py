#!/usr/bin/env python3
"""verify_tier.py -- the integration checks a set of changed paths needs.

    python3 scripts/overnight/verify_tier.py [--json] [--run] PATH...
    python3 scripts/overnight/verify_tier.py [--json] [--run] --range BASE..HEAD

Every path is one of four tiers, and a set takes the highest of its paths:

    docs     docs/, todo/, gh-pages/, specs/, Markdown outside the machinery directories
    tooling  scripts/, .claude/, .githooks/, .conclave/, .agents/, .github/, tests/ and host config files
    product  src/, include/, user/, tools/, resources/, the Makefile, and the scripts and data the build
             and the product checks read
    boot     BOOT_PATHS: the kernel and boot surface, and what only the smoke matrix exercises

A path no rule names is `boot`: a new top-level directory gets every check until someone classifies it.
The checks are cumulative (`checks`), so a tier never skips one a lower tier runs, and a path that a
tier's check executes classifies at that tier or higher, or a change to the checker would skip its own
check (tests enforce both against the build and smoke scripts).

BOOT_PATHS is the one boot-path list: the post-commit smoke hook, the commit gate's smoke check and the
section manifest read it from here. It is the whole kernel and boot surface, not the hand-picked boot
files: a narrower list missed two boot breaks (the record is in post_commit_smoketest_boot.py).

`--run` runs each check through scripts/overnight/run-artifact.sh (heavy ones through
scripts/hooks/heavy.sh, which queues them with bosun) and stops at the first failure (exit 1).
Design: docs/specs/2026-12-02-scripted-integrator-design.md part 2.
"""
from __future__ import annotations

import argparse
import json
import os
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
TIERS = ("docs", "tooling", "product", "boot")

# Each entry is a path prefix: one ending in "/" names a directory, any other names a file or a file-name
# prefix (`scripts/build` covers build.sh and build-eif.py).
BOOT_PATHS = (
    "src/boot/", "src/kernel/", "src/libc/", "include/kernel/", "include/boot/",
    "resources/boot/", "boot.conf", "keys/", "shim/",
    # What the smoke matrix and the smoke test run or read, and nothing lower runs: the UKI packer (the
    # matrix's UKI-direct legs), the ESP staging and signing, the verdict helpers and their baseline.
    "scripts/test-smoke", "scripts/test-secureboot-smoke.sh", "scripts/smoke-", "scripts/log-baseline.txt",
    "scripts/lib/boot-conf-lock.sh", "scripts/uki-pack.sh", "scripts/stage-esp-loader.sh",
    "scripts/sign-efi.sh", "scripts/secure-boot/", "scripts/extract-shim-ca.sh",
    "tools/BOOTX64", "tools/uefi-varstore/", "tools/boot-header-tests/",
)
PRODUCT_PATHS = (
    "src/", "include/", "user/", "tools/", "abi/", "resources/", "Makefile", "shim-review/",
    # The files the Makefile installs into the image.
    "tests/usermode.manifest", "tests/usermode-cleanup.manifest", "tests/perf-baseline.json",
    # The scripts and data the build and the product checks (build.sh, CI-parity test.sh) run or read.
    "scripts/build", "scripts/gen-", "scripts/release/", "scripts/abi-stamp-check.sh",
    "scripts/check-release-symbols.sh", "scripts/lib/release-seam-inventory.py",
    "scripts/overnight/bss-headroom.py", "scripts/overnight/receipts.py", "scripts/brand_contract.py",
    "scripts/test.sh", "scripts/test-coverage.sh", "scripts/run-with-boot-conf.sh",
    "scripts/with-boot-conf-lock.sh", "scripts/ci-qemu-version.txt",
)
TOOLING_PATHS = (
    "scripts/", ".claude/", ".githooks/", ".conclave/", ".agents/", ".github/", "tests/",
    "ruff.toml", ".mcp.json", "helio.conf", "project.json", ".gitignore", ".gitattributes", ".mailmap",
)
DOCS_PATHS = ("docs/", "todo/", "gh-pages/", "specs/", "LICENSE")
# Markdown is docs except where it is the machinery itself (skills, agent prompts, hook manifests).
_MACHINERY_DIRS = (".claude/", ".agents/", ".conclave/", ".github/", ".githooks/")

_CONTROL_PLANE_MATCH = "scripts/overnight/control-plane-match.sh"


def _under(path: str, prefixes: tuple[str, ...]) -> bool:
    return any(path == p.rstrip("/") or path.startswith(p) for p in prefixes)


def tier_of(path: str) -> str:
    """The tier of one repository-relative path."""
    p = path.strip()
    while p.startswith("./"):
        p = p[2:]
    if _under(p, BOOT_PATHS):
        return "boot"
    if _under(p, PRODUCT_PATHS):
        return "product"
    if p.endswith(".md") and not _under(p, _MACHINERY_DIRS):
        return "docs"
    if _under(p, TOOLING_PATHS):
        return "tooling"
    if _under(p, DOCS_PATHS):
        return "docs"
    return "boot"


def is_boot(path: str) -> bool:
    """True for a path in the boot tier (BOOT_PATHS, or a path no rule names)."""
    return tier_of(path) == "boot"


def classify(paths) -> str:
    """The highest tier of a path set; an empty set needs only the docs checks."""
    ranks = [TIERS.index(tier_of(p)) for p in paths if p and p.strip()]
    return TIERS[max(ranks)] if ranks else "docs"


def touches_control_plane(paths, root: Path = ROOT) -> bool:
    """Whether a path is in the runner control-plane manifest, by the matcher the git hooks use. A matcher
    that cannot answer counts as a match: the suite runs rather than being skipped."""
    names = [p for p in paths if p and p.strip()]
    if not names:
        return False
    try:
        r = subprocess.run(["bash", str(root / _CONTROL_PLANE_MATCH), *names], cwd=root,
                           capture_output=True, text=True, timeout=60)
    except (OSError, subprocess.TimeoutExpired):
        return True
    return r.returncode != 1


def checks(tier: str, paths, root: Path = ROOT, paths_file: str = "<changed-paths file>") -> list[dict]:
    """The checks for `tier`, cumulative: every check of a lower tier comes first. `paths_file` is the file
    of changed paths the tooling pack scopes itself by (TEST_TOOLING_CHANGED_PATHS)."""
    if tier not in TIERS:
        raise ValueError(f"unknown tier {tier!r}")
    rank = TIERS.index(tier)
    out = [
        {"label": "lint", "cmd": ["bash", "scripts/lint.sh"], "heavy": False},
        {"label": "site", "cmd": ["python3", "scripts/site/build.py", "--check"], "heavy": False},
        {"label": "plan", "cmd": ["python3", "scripts/todo-plan.py", "--check"], "heavy": False},
    ]
    if rank >= TIERS.index("tooling"):
        out.append({"label": "tooling",
                    "cmd": ["env", f"TEST_TOOLING_CHANGED_PATHS={paths_file}", "bash", "scripts/test-tooling.sh",
                            "--quiet"], "heavy": True})
        if touches_control_plane(paths, root):
            out.append({"label": "runner-suite", "cmd": ["bash", "scripts/overnight/tests/run-all.sh"],
                        "heavy": True})
    if rank >= TIERS.index("product"):
        out.append({"label": "build", "cmd": ["bash", "scripts/build.sh"], "heavy": True})
        out.append({"label": "ci-parity", "cmd": ["env", "CI_PARITY=1", "bash", "scripts/test.sh"], "heavy": True})
    if rank >= TIERS.index("boot"):
        out.append({"label": "smoke-matrix", "cmd": ["bash", "scripts/test-smoke-matrix.sh"], "heavy": True})
    for c in out:
        inner = (["bash", "scripts/hooks/heavy.sh"] if c["heavy"] else []) + c["cmd"]
        c["argv"] = ["bash", "scripts/overnight/run-artifact.sh", f"verify-{c['label']}", "--", *inner]
    return out


def range_paths(spec: str, root: Path = ROOT) -> list[str]:
    """Every path a BASE..HEAD range adds, changes or removes (a rename counts as both of its names)."""
    base, sep, head = spec.partition("..")
    if not sep or not base or not head:
        raise ValueError(f"--range wants BASE..HEAD, got {spec!r}")
    r = subprocess.run(["git", "diff", "--no-renames", "--name-only", base, head], cwd=root,
                       capture_output=True, text=True, timeout=60)
    if r.returncode != 0:
        raise RuntimeError(f"git diff {spec} failed: {r.stderr.strip()}")
    return [ln for ln in r.stdout.splitlines() if ln.strip()]


def run_checks(plan: list[dict], root: Path = ROOT, runner=subprocess.run) -> tuple[bool, list[dict]]:
    """Run the checks in order, stopping at the first that fails. Each result keeps run-artifact's envelope
    (its last stdout line) so a caller reads the verdict and the transcript path, never the raw output."""
    results = []
    for c in plan:
        # deadline: heavy.sh hands each heavy check to bosun, whose budget stops a runaway job; the caller
        # (the integrator) owns the wall clock.
        r = runner(c["argv"], cwd=root, capture_output=True, text=True)
        lines = [ln for ln in (r.stdout or "").splitlines() if ln.strip()]
        try:
            envelope = json.loads(lines[-1]) if lines else None
        except ValueError:
            envelope = None
        results.append({"label": c["label"], "exit": r.returncode, "envelope": envelope})
        if r.returncode != 0:
            return False, results
    return True, results


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description="The integration checks a set of changed paths needs.")
    ap.add_argument("paths", nargs="*")
    ap.add_argument("--range", dest="range_spec", help="classify the paths a BASE..HEAD range touches")
    ap.add_argument("--json", action="store_true", help="print the tier and checks as JSON")
    ap.add_argument("--run", action="store_true", help="run the checks, stopping at the first failure")
    args = ap.parse_args(argv)
    paths = list(args.paths)
    if args.range_spec:
        try:
            paths += range_paths(args.range_spec)
        except (ValueError, RuntimeError, subprocess.TimeoutExpired) as exc:
            print(f"verify_tier: {exc}", file=sys.stderr)
            return 2
    tier = classify(paths)
    paths_file = "<changed-paths file>"
    if args.run:
        out_dir = ROOT / "build" / "verify-tier"
        out_dir.mkdir(parents=True, exist_ok=True)
        listing = out_dir / f"changed-paths-{os.getpid()}.txt"
        listing.write_text("".join(p + "\n" for p in paths), encoding="utf-8")
        paths_file = str(listing)
    plan = checks(tier, paths, ROOT, paths_file)
    if not args.run:
        if args.json:
            print(json.dumps({"tier": tier, "paths": len(paths), "checks": plan}))
        else:
            print(f"tier: {tier} ({len(paths)} path(s))")
            for c in plan:
                print("  " + " ".join(c["argv"]))
        return 0
    ok, results = run_checks(plan)
    report = {"tier": tier, "paths": len(paths), "ok": ok, "results": results}
    print(json.dumps(report) if args.json else
          "\n".join([f"tier: {tier}"] + [f"  {r['label']}: exit {r['exit']}" for r in results]
                    + [f"verify_tier: {'all checks passed' if ok else 'a check failed'}"]))
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
