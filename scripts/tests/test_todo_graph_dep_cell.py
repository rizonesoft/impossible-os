#!/usr/bin/env python3
"""The Implementation Order Depends-On parser reads every section a cell names."""
import importlib.util
import pathlib
import sys

BUILD = pathlib.Path(__file__).resolve().parents[1] / "todo-graph" / "build.py"
sys.path.insert(0, str(BUILD.parent))
_spec = importlib.util.spec_from_file_location("todo_graph_build", BUILD)
B = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(B)
S = "§"


def test_plus_joined_sections_are_each_a_dependency():
    assert B._parse_dep_cell(f"{S}4+{S}5+{S}6; `task_create_user()` (exists)") == [
        {"target": "self", "sections": [4, 5, 6]}]


def test_spaced_plus_is_unchanged():
    assert B._parse_dep_cell(f"{S}4 + {S}5") == [{"target": "self", "sections": [4, 5]}]


def test_plus_after_a_cross_file_target_binds_to_it():
    assert B._parse_dep_cell(f"T11 {S}1+{S}3") == [{"target": "T11", "sections": [1, 3]}]


if __name__ == "__main__":
    import pytest
    sys.exit(pytest.main([__file__, "-q"]))
