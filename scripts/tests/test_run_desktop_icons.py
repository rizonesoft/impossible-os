#!/usr/bin/env python3
"""Each desktop shortcut of `scripts/run-desktop.sh` carries its own badge on the logo.

Until 2026-11-20 all three (Start, Watch, Stop) carried the same plain logo, so they could not be told apart
on the desktop, where the other projects' run shortcuts carry a runner, eye or stop badge.
"""
from __future__ import annotations

import importlib.util
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
_spec = importlib.util.spec_from_file_location("campaign_icon", ROOT / "scripts" / "campaign-icon.py")
assert _spec is not None and _spec.loader is not None
icon = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(icon)

# The badge colour each shortcut must carry: Start runs Claude, Watch is the eye, Stop the stop square.
EXPECTED = {"start": "claude", "watch": "watch", "stop": "stop"}


def badge_fill(path: Path) -> tuple[int, int, int]:
    """The colour inside the badge ring of the 256-pixel frame, below the white mark."""
    width, _, rgba = icon.read_ico(path.read_bytes())[256]
    radius = 256 * 0.24
    centre = 256 - radius - 256 * 0.01
    x, y = round(centre), round(centre + radius * 0.75)
    o = (y * width + x) * 4
    return tuple(rgba[o:o + 3])


# rsvg-convert is optional (scripts/setup.sh does not install it; without it the shortcuts keep the WSL icon).
# The shortcuts' icons are made on the WSL side of the Windows host (bash and GNU timeout).
@unittest.skipUnless(shutil.which("rsvg-convert") and shutil.which("timeout"), "needs rsvg-convert and timeout")
class RunDesktopIconsTest(unittest.TestCase):
    def test_each_shortcut_has_its_own_badge(self):
        with tempfile.TemporaryDirectory() as tmp:
            # GNU timeout runs bash in a process group of its own and, on expiry or on a TERM from the
            # runner (it stays in the test's group, so the runner's group kill reaches it), signals that
            # whole group: rsvg-convert and python3 stop with bash.
            done = subprocess.run(["timeout", "--kill-after=5", "120",
                                   "bash", "-c", 'source scripts/run-desktop.sh && make_icons "$1"', "_", tmp],
                                  cwd=ROOT, check=False,
                                  creationflags=subprocess.CREATE_NO_WINDOW if os.name == "nt" else 0)
            self.assertEqual(done.returncode, 0, "make_icons failed (124: timed out)")
            fills = {}
            for verb, badge in EXPECTED.items():
                path = Path(tmp) / f"impossible-os-{verb}.ico"
                self.assertTrue(path.is_file(), f"no icon for {verb}")
                want = icon.hex_colour(icon.BADGES[badge][0])
                got = badge_fill(path)
                self.assertTrue(all(abs(a - b) <= 6 for a, b in zip(got, want)),
                                f"{verb}: badge colour {got}, expected {want} ({badge})")
                fills[verb] = got
            self.assertEqual(len(set(fills.values())), 3, "the three shortcuts must look different")
            terminals = {e: (Path(tmp) / f"impossible-os-terminal-{e}.ico").read_bytes() for e in ("claude", "codex", "agy")}
            self.assertEqual(len(set(terminals.values())), 3, "the three terminals must look different")
            self.assertNotEqual(terminals["claude"], (Path(tmp) / "impossible-os-start.ico").read_bytes())


# A terminal opened on a scratch repository: git is real, the writer and tmux are stubs that only record their call.
@unittest.skipUnless(os.name == "posix" and shutil.which("timeout"), "runs on the WSL side")
class TerminalTest(unittest.TestCase):
    def setUp(self):
        self._tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self._tmp.cleanup)
        self.tmp = Path(self._tmp.name).resolve()
        self.root, self.calls = self.tmp / "OS", self.tmp / "calls"
        bare = self.tmp / "origin.git"
        self.git(self.tmp, "init", "-q", "--bare", "-b", "main", str(bare))
        self.git(self.tmp, "clone", "-q", str(bare), str(self.root))
        (self.root / "scripts/overnight").mkdir(parents=True)
        shutil.copy(ROOT / "scripts/run-desktop.sh", self.root / "scripts/run-desktop.sh")
        (self.root / "scripts/overnight/run-common.sh").write_text("RUN_SESSION=x\nrun_target() { echo x; }\ntmux() { command tmux -S /the-runs-server \"$@\"; }\n")
        self.commit("one")
        bindir = self.tmp / "bin"
        bindir.mkdir()
        for name in ("claude", "codex", "agy"):
            (bindir / name).write_text("#!/bin/sh\nexit 0\n")
        (bindir / "tmux").write_text(f'#!/bin/sh\necho "$@" >> "{self.calls}"\n[ "$3" != has-session ]\n')
        for f in bindir.iterdir():
            f.chmod(0o755)
        self.env = {**os.environ, "PATH": f"{bindir}:{os.environ['PATH']}"}

    def git(self, cwd, *args):
        return subprocess.run(["git", "-c", "user.name=t", "-c", "user.email=t@example.invalid", "-C", str(cwd), *args],
                              check=True, capture_output=True, text=True, timeout=30).stdout.strip()

    def commit(self, text):
        (self.root / "f").write_text(text)
        self.git(self.root, "add", "-A")
        self.git(self.root, "commit", "-qm", text)
        self.git(self.root, "push", "-q", "origin", "HEAD:main")
        return self.git(self.root, "rev-parse", "HEAD")

    def open(self, engine):
        return subprocess.run(["timeout", "--kill-after=5", "60", "bash", "scripts/run-desktop.sh", "terminal", engine],
                              cwd=self.root, env=self.env, capture_output=True, text=True, stdin=subprocess.DEVNULL)

    def test_each_engine_opens_in_its_own_worktree_at_main(self):
        sys.path.insert(0, str(ROOT / "scripts/watcher"))
        import sessions
        sock = sessions.socket_of("")
        self.env["TMUX_TMPDIR"] = str(self.tmp)
        # This launcher's own: a hand-run session of another repository (the SDK's glyph design) has its own launcher.
        listed = {e["session"]: sessions.socket_of(e.get("server", "")) for e in sessions.load(ROOT)
                  if e["kind"] == "manual" and e["repository"].startswith("../impossible-os-terminal-")}
        self.assertEqual(listed, {f"impossible-os-terminal-{e}": sock for e in ("claude", "codex", "agy")})
        for engine, launched in (("claude", "claude"), ("codex", "codex --no-daemon"), ("agy", "agy")):
            done = self.open(engine)
            self.assertEqual(done.returncode, 0, done.stderr)
            wt = self.tmp / f"impossible-os-terminal-{engine}"
            self.assertEqual(self.git(wt, "rev-parse", "HEAD"), self.git(self.root, "rev-parse", "origin/main"))
            made = [c for c in self.calls.read_text().splitlines() if c.startswith(f"-S {sock} new-session")][-1]
            self.assertIn(f"-c {wt} ", made)
            self.assertIn(f" {launched} ; set-environment -t =impossible-os-terminal-{engine} -F IMPOSSIBLE_OS_WRITER_PANE", made)
        # Every call names the one socket the watcher reads, whatever the run recorded and TMUX_TMPDIR says.
        self.assertTrue(all(c.startswith(f"-S {sock} ") for c in self.calls.read_text().splitlines()))
        self.assertNotEqual(self.open("lane-1").returncode, 0)

    def test_a_clean_worktree_follows_main_and_one_with_work_is_left_alone(self):
        wt = self.tmp / "impossible-os-terminal-claude"
        self.open("claude")
        newer = self.commit("two")
        self.open("claude")
        self.assertEqual(self.git(wt, "rev-parse", "HEAD"), newer)
        (wt / "f").write_text("my edit")
        self.commit("three")
        self.assertEqual(self.open("claude").returncode, 0)
        self.assertEqual((self.git(wt, "rev-parse", "HEAD"), (wt / "f").read_text()), (newer, "my edit"))
        self.git(wt, "commit", "-qam", "mine, not on main")
        mine = self.git(wt, "rev-parse", "HEAD")
        self.open("claude")
        self.assertEqual(self.git(wt, "rev-parse", "HEAD"), mine)


if __name__ == "__main__":
    unittest.main()
