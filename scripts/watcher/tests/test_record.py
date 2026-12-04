#!/usr/bin/env python3
"""The recorder's loop detector: a numbered chain of the same commit reads as one repeated subject."""
import sys
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import record  # noqa: E402


class LoopAlerts(unittest.TestCase):
    def test_ordinal_chain_on_main_alerts(self):
        subjects = [f"overnight: integrator shadow cycle {o} redesign pass fixes"
                    for o in ("sixth", "fifth", "fourth", "third", "second")] + ["todo: split the integrator"]
        alerts = record.loop_alerts("main", subjects)
        self.assertEqual(len(alerts), 1)
        self.assertIn("main repeated subject x5", alerts[0])

    def test_numbered_rounds_alert(self):
        subjects = [f"overnight: shadow cycle round {n} fixes" for n in (1, 2, 3)]
        self.assertEqual(len(record.loop_alerts("lane-1", subjects)), 1)

    def test_distinct_work_is_silent(self):
        subjects = ["kernel: pmm zone split", "docs: pmm page", "todo: stamp section 4", "fs: ixfs journal replay"]
        self.assertEqual(record.loop_alerts("main", subjects), [])


if __name__ == "__main__":
    unittest.main()
