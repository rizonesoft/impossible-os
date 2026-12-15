#!/usr/bin/env python3
"""The lane registry (scripts/lane_registry.py): every lane by number, 1 to 19."""
import importlib
import pathlib
import sys

import pytest

SCRIPTS = pathlib.Path(__file__).resolve().parents[1]
sys.path.insert(0, str(SCRIPTS))
reg = importlib.import_module("lane_registry")

ENTRY = 'number = 10\nname = "mechanics"\nkind = "session"\nengine = "claude"\nrepository = "../m"\nsession = "s"\n'


def _bad(text):
    with pytest.raises(reg.RegistryError):
        reg.parse_registry(text)


def test_an_entry_out_of_range_duplicated_or_of_an_unknown_kind_is_refused():
    reg.parse_registry("[[entry]]\n" + ENTRY)
    _bad("[[entry]]\n" + ENTRY.replace("number = 10", "number = 20"))
    _bad("[[entry]]\n" + ENTRY.replace("number = 10", "number = 17"))             # 17..19 require kind = "manual"
    _bad("[[entry]]\n" + ENTRY + "[[entry]]\n" + ENTRY)                          # one name twice
    _bad("[[entry]]\n" + ENTRY.replace('kind = "session"', 'kind = "lane"'))     # lanes live in the lane map
    _bad("[[entry]]\n" + ENTRY.replace('repository = "../m"', 'repository = "/abs"'))
    _bad("[[entry]]\n" + ENTRY + 'server = "tcp://x"\n')
    _bad("[[entry]]\n" + ENTRY + 'extra = 1\n')


def test_the_shipped_registry_lists_every_number_and_none_is_missing():
    rows = reg.rows(SCRIPTS.parent)
    assert [r["number"] for r in rows] == list(range(1, 20))
    assert not [r["number"] for r in rows if r["state"] == "missing"]
    names = {w["name"] for r in rows for w in r["writers"]}
    assert {"watcher", "sdk", "brand", "lane-17", "lane-18", "lane-19"} <= names
    assert "mechanics" not in names and "lane-5-codex" not in names
    # The three worker lanes are in the lane map; the numbers the three-lane system removed read as retired.
    assert [[w["kind"] for w in rows[n - 1]["writers"]] for n in (1, 2, 3)] == [["lane"], ["lane"], ["lane"]]
    assert all(rows[n - 1]["state"] == "retired" and not rows[n - 1]["writers"] for n in (4, 5, 6, 7, 8, 10, 11, 12))
    # Manual operator lanes 17 (Claude), 18 (Codex), 19 (Gemini).
    assert [(rows[n - 1]["writers"][0]["kind"], rows[n - 1]["writers"][0]["engine"]) for n in (17, 18, 19)] == [
        ("manual", "claude"), ("manual", "codex"), ("manual", "agy"),
    ]
    # Lane 14: a mapped lane (agy or codex) until lane 3 takes over, or retired with no writer at all.
    lane14 = [(w["kind"], w["engine"]) for w in rows[13]["writers"] if w["kind"] == "lane"]
    assert (len(lane14) == 1 and lane14[0][0] == "lane" and lane14[0][1] in ("agy", "codex")) or (
        rows[13]["state"] == "retired" and not lane14
    )
    assert reg.number_of(SCRIPTS.parent, "mechanics") is None and reg.number_of(SCRIPTS.parent, "brand") == 16
    assert reg.number_of(SCRIPTS.parent, "lane-17") == 17 and reg.number_of(SCRIPTS.parent, "lane-19") == 19


def test_an_unknown_engine_or_one_session_under_two_names_is_refused():
    _bad("[[entry]]\n" + ENTRY.replace('engine = "claude"', 'engine = "gpt"'))
    other = ENTRY.replace('name = "mechanics"', 'name = "other"').replace("number = 10", "number = 9")
    _bad("[[entry]]\n" + ENTRY + "[[entry]]\n" + other)                          # session "s" on one server twice


def test_a_fifo_at_the_registry_path_refuses_at_once(tmp_path):
    import os
    import shutil
    import time
    (tmp_path / ".conclave").mkdir()
    shutil.copy(SCRIPTS.parent / ".conclave/lanes.toml", tmp_path / ".conclave/lanes.toml")
    os.mkfifo(tmp_path / reg.REGISTRY)
    t = time.monotonic()
    with pytest.raises(reg.RegistryError):
        reg.rows(tmp_path)
    assert time.monotonic() - t < 5


def test_a_name_with_no_definition_has_no_number(tmp_path):
    assert reg.number_of(SCRIPTS.parent, "lane-9") is None                       # lane-shaped, never registered


def test_every_row_the_shipped_lane_14_pin_reaches_is_one_a_worker_can_claim():
    """A pinned lane waits on its pin: a pinned row only the orchestrator may edit would hold lane 14 forever."""
    import lanes
    bus = importlib.import_module("lane_bus")
    root = SCRIPTS.parent
    cfg = lanes.working_map(root)["lanes"].get("lane-14")
    if cfg is None:
        return                                                                    # retired
    rows = bus._focus_rows(root)
    reached = [(f, n) for ph in rows for (f, n) in rows[ph] if bus._pin_match(root, cfg, {"todo_file": f, "section": n}, rows)]
    assert reached
    assert not [f for f, _ in reached if lanes.covers_orchestrator_only(f) and not lanes.is_handoff_protected(f)], reached


def test_retiring_a_lane_retires_the_session_migrating_into_it(tmp_path):
    """A self-contained map with a temporary lane 14 and a registry entry migrating into it; retiring the lane (the
    lifecycle's own map rewrite) leaves number 14 retired and empty."""
    import lanes
    sys.path.insert(0, str(SCRIPTS / "overnight" / "tests"))
    import test_four_lanes as fl
    (tmp_path / ".conclave").mkdir()
    lane14 = ('\n[lane.lane-14]\nengine = "codex"\nmodel = "gpt-6.3-astra"\nworktree = "../l14"\npaths = []\n'
              'output = "commits"\nrole = "worker"\nbranch = "lane/lane-14"\ntemporary = true\npin = ["phase 4"]\nlimits = { memory = "6G", cpu = "200%" }\n')
    mapped = fl.FOUR_LANE_MAP + lane14
    (tmp_path / ".conclave/lanes.toml").write_text(mapped)
    (tmp_path / reg.REGISTRY).write_text('[[entry]]\nnumber = 14\nname = "lane-14-standalone"\nkind = "session"\n'
                                         'engine = "codex"\nrepository = "../l14"\nsession = "s14"\n'
                                         'migrating_to = "lane-14"\n')
    assert {w["name"] for w in reg.rows(tmp_path)[13]["writers"]} == {"lane-14", "lane-14-standalone"}
    (tmp_path / ".conclave/lanes.toml").write_text(lanes._map_without(mapped, "lane-14"))
    row = reg.rows(tmp_path)[13]
    assert row["state"] == "retired" and row["writers"] == [], row
    _bad("[[entry]]\n" + ENTRY + 'migrating_to = "lane-9"\n')                    # not its own number
