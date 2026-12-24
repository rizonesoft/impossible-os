#!/usr/bin/env python3
"""The temporary folder a suite runs in: removed always, and a suite that leaves something there fails."""

import os
import pathlib
import signal
import subprocess
import sys
import tempfile
import time
import unittest

TOOL = pathlib.Path(__file__).resolve().parents[1] / "clean_tmp.py"


class CleanTmp(unittest.TestCase):
    def setUp(self):
        held = tempfile.TemporaryDirectory()
        self.addCleanup(held.cleanup)
        self.tmp = pathlib.Path(held.name)
        self.env = {**os.environ, "TMPDIR": str(self.tmp)}

    def suite(self, code):
        return subprocess.run([sys.executable, str(TOOL), sys.executable, "-c", "import os, sys, tempfile\n" + code],
                              env=self.env, capture_output=True, text=True, timeout=60)

    def test_a_clean_suite_passes(self):
        r = self.suite("tempfile.TemporaryDirectory().cleanup()")
        self.assertEqual((r.returncode, r.stdout), (0, ""))
        self.assertEqual(list(self.tmp.iterdir()), [])

    def test_a_suite_that_leaves_a_folder_fails_and_names_it(self):
        r = self.suite("d = tempfile.mkdtemp(prefix='left-'); os.mkdir(d + '/in'); os.chmod(d + '/in', 0)")
        self.assertEqual(r.returncode, 1)
        self.assertIn("clean-tmp: left 1 in its temporary folder: left-", r.stdout)
        self.assertEqual(list(self.tmp.iterdir()), [])

    def test_a_child_of_the_suite_is_held_to_it_too(self):
        r = self.suite("import subprocess; subprocess.run(['mktemp', '-d'], check=True, capture_output=True)")
        self.assertEqual(r.returncode, 1)
        self.assertEqual(list(self.tmp.iterdir()), [])

    def test_a_failed_suite_keeps_its_own_code(self):
        r = self.suite("tempfile.mkdtemp(); sys.exit(7)")
        self.assertEqual(r.returncode, 7)
        self.assertEqual(list(self.tmp.iterdir()), [])

    def test_a_stopped_suite_leaves_nothing(self):
        code = "import tempfile, time; tempfile.mkdtemp(); print('up', flush=True); time.sleep(30)"
        p = subprocess.Popen([sys.executable, str(TOOL), sys.executable, "-c", code], env=self.env,
                             stdout=subprocess.PIPE, text=True)
        self.addCleanup(p.stdout.close)
        self.assertEqual(p.stdout.readline(), "up\n")
        start = time.monotonic()
        p.send_signal(signal.SIGTERM)
        self.assertEqual(p.wait(timeout=20), 128 + signal.SIGTERM)
        self.assertLess(time.monotonic() - start, 15)
        self.assertEqual(list(self.tmp.iterdir()), [])

    def test_a_module_that_owns_its_folder_leaves_nothing_when_it_fails(self):
        code = (f"import sys; sys.path.insert(0, {str(TOOL.parent)!r}); import clean_tmp, tempfile, subprocess\n"
                "f = clean_tmp.own(); assert tempfile.mkdtemp().startswith(str(f))\n"
                "assert subprocess.check_output(['mktemp', '-d'], text=True).startswith(str(f))\n"
                "raise SystemExit(3)")
        r = subprocess.run([sys.executable, "-c", code], env=self.env, capture_output=True, text=True, timeout=60)
        self.assertEqual((r.returncode, r.stderr), (3, ""))
        self.assertEqual(list(self.tmp.iterdir()), [])


if __name__ == "__main__":
    unittest.main()
