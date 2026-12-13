"""claim-next sees a main-only file a section names without its directory (2026-12-08)."""
from __future__ import annotations

import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(ROOT / "scripts"))
import lane_bus as lb  # noqa: E402  the scripts directory is put on the path just above

MAP = {"claude_paths": ["scripts/codex-dispatch.sh", "scripts/overnight/heartbeat.sh", "scripts/lib/"]}
TODO = "todo/00-infrastructure/TODO-08-automation-hardening.md"


def test_a_bare_routed_file_name_is_leased_by_its_path_and_refused_for_a_worker():
    paths, why = lb._infer_leased_paths(ROOT, TODO, "Bound the probe in `codex-dispatch.sh`.", lane_map=MAP)
    assert why is None and "scripts/codex-dispatch.sh" in paths, paths
    assert lb._refuse_claude_routed(MAP, paths, is_main=False)


def test_a_bare_orchestrator_only_file_name_refuses_a_worker():
    paths, why = lb._infer_leased_paths(ROOT, "todo/08-graphics-ui/TODO-01-graphics-asset-foundation.md",
                                        "Update `lanes.toml` with the new rule.", lane_map=MAP)
    assert why and ".conclave/lanes.toml" in why, why
    # Handoff-protected bare names still refuse when protected handoff is off, and stay out of leased_paths when on.
    paths_off, why_off = lb._infer_leased_paths(ROOT, "todo/08-graphics-ui/TODO-01-graphics-asset-foundation.md",
                                                "Update `brand-contract.json` with the new rule.",
                                                allow_protected_handoff=False, lane_map=MAP)
    assert why_off and "docs/design/brand-contract.json" in why_off, (paths_off, why_off)
    paths_on, why_on = lb._infer_leased_paths(ROOT, "todo/08-graphics-ui/TODO-01-graphics-asset-foundation.md",
                                              "Update `brand-contract.json` with the new rule.",
                                              allow_protected_handoff=True, lane_map=MAP)
    assert why_on is None and "docs/design/brand-contract.json" not in paths_on, (paths_on, why_on)


def test_main_may_lease_the_bare_named_file():
    paths, why = lb._infer_leased_paths(ROOT, TODO, "Edit brand-contract.json.", allow_orchestrator=True,
                                        lane_map=MAP)
    assert why is None and "docs/design/brand-contract.json" in paths, paths


def test_a_prose_word_or_unguarded_name_adds_nothing():
    paths, why = lb._infer_leased_paths(ROOT, TODO, "The heartbeat probe and helper.py stay bounded.", lane_map=MAP)
    assert why is None and paths == [TODO], paths


def test_a_name_two_guarded_files_share_is_not_guessed():
    shared = {"claude_paths": ["scripts/a/run.sh", "scripts/b/run.sh"]}
    assert "run.sh" not in lb._guarded_by_name(shared)
