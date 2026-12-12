"""Lane 10's launcher starts the writer the operator chose: Neon by default, Claude on request."""
import subprocess
import unittest
from pathlib import Path

SCRIPT = Path(__file__).resolve().parents[1] / "mechanics" / "mechanics.sh"


def writer(*engine):
    return subprocess.run(["bash", str(SCRIPT), "writer", *engine], capture_output=True, text=True, timeout=30)


class MechanicsWriterTest(unittest.TestCase):
    def test_the_default_writer_is_antigravity_on_neon_at_medium(self):
        r = writer()
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertIn("agy --model=gemini-4-neon-medium --effort=medium", r.stdout)
        self.assertIn("RUN_ENGINE=agy", r.stdout)
        self.assertIn("--prompt-interactive='Read docs/infrastructure/lane-prompts/mechanics.md", r.stdout)

    def test_claude_is_still_available_on_request(self):
        r = writer("claude")
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertIn("claude --dangerously-skip-permissions --model opus", r.stdout)
        self.assertIn("RUN_ENGINE=claude", r.stdout)

    def test_an_unknown_engine_is_refused(self):
        r = writer("codex")
        self.assertEqual(r.returncode, 2)
        self.assertIn("unknown engine", r.stderr)


if __name__ == "__main__":
    unittest.main()
