#!/usr/bin/env python3
"""scripts/plan-advice.sh: one look at a section's plan by the other engine, which never holds the run."""
import pathlib
import shutil
import subprocess
import tempfile
import time

ROOT = pathlib.Path(__file__).resolve().parents[3]


class Repo:
    def __init__(self, tmp, agy, claude=None):
        self.root = pathlib.Path(tmp)
        (self.root / "scripts").mkdir()
        shutil.copy(ROOT / "scripts" / "plan-advice.sh", self.root / "scripts")
        self.bin = self.root / "bin"
        self.bin.mkdir()
        if agy is not None:
            fake = self.bin / "agy"
            fake.write_text(f"#!/bin/sh\n[ \"$1\" = usage ] && {{ cat {self.root}/usage; exit; }}\n"
                            f"[ \"$1\" = models ] && {{ cat {self.root}/models; exit; }}\necho \"$@\" >> {self.root}/calls\n{agy}\n")
            fake.chmod(0o755)
            self.models("claude-opus-5-5-high")
        if claude is not None:
            fake = self.bin / "claude"
            fake.write_text(f"#!/bin/sh\necho \"$@\" >> {self.root}/claude-calls\n{claude}\n")
            fake.chmod(0o755)

    def models(self, *names):
        (self.root / "models").write_text("Fetching available models...\n" + "".join(f"{n}\tA Name\n" for n in names))

    def usage(self, **left):
        (self.root / "usage").write_text("".join(
            f"{pool}\tWeekly Limit Remaining\t{n}%\tx\n{pool}\tFive Hour Limit Remaining\t0%\tx\n"
            for pool, n in (("Gemini Models", left["gemini"]), ("Claude and GPT models", left["opus"]))))

    def run(self, **env):
        base = {"PATH": f"{self.bin}:/usr/bin:/bin", "HOME": str(self.root), "CLAUDECODE": "1"}
        done = subprocess.run(["bash", str(self.root / "scripts" / "plan-advice.sh"), "todo/x/TODO-01-a.md", "3"],
                              env={k: v for k, v in {**base, **env}.items() if v is not None},
                              capture_output=True, text=True, timeout=30)
        return done.returncode, done.stdout

    def calls(self):
        f = self.root / "calls"
        return f.read_text().count("--print") if f.exists() else 0


def test_the_advice_is_printed_and_asked_for_once():
    with tempfile.TemporaryDirectory() as tmp:
        r = Repo(tmp, "echo finding one")
        assert r.run() == (0, "finding one\n")
        assert r.run() == (0, "finding one\n")
        assert r.calls() == 1
        sent = (r.root / "calls").read_text()
        assert "--sandbox" in sent and "--dangerously-skip-permissions" not in sent
        assert "todo/x/TODO-01-a.md, section 3" in sent


def test_a_failure_never_holds_the_run_and_is_asked_again():
    with tempfile.TemporaryDirectory() as tmp:
        r = Repo(tmp, "echo partial; exit 7")
        rc, out = r.run()
        assert rc == 0 and out == "plan advice: none (agy ended with status 7)\n"
        r.run()
        assert r.calls() == 2, "a failed answer was kept as the section's advice"
        assert not list((r.root / ".claude/overnight/plan-advice").iterdir())


def gone(child):
    """True once the process has ended (a zombie counts: nobody is left to reap it)."""
    for _ in range(50):
        try:
            if pathlib.Path(f"/proc/{child}/stat").read_text().rsplit(")", 1)[1].split()[0] == "Z":
                return True
        except FileNotFoundError:
            return True
        time.sleep(0.1)
    return False


def test_a_hung_gemini_is_stopped_with_its_children():
    with tempfile.TemporaryDirectory() as tmp:
        r = Repo(tmp, f"sleep 60 & echo $! > {tmp}/child; wait")
        start = time.monotonic()
        rc, out = r.run(PLAN_ADVICE_SECS="1")
        assert rc == 0 and "none" in out and time.monotonic() - start < 20
        assert gone((r.root / "child").read_text().strip())


def test_a_helper_left_behind_by_a_good_answer_is_stopped():
    with tempfile.TemporaryDirectory() as tmp:
        r = Repo(tmp, f"sleep 60 > /dev/null 2>&1 & echo $! > {tmp}/child; echo finding")
        assert r.run() == (0, "finding\n")
        assert gone((r.root / "child").read_text().strip())


def test_no_agy_is_no_advice():
    with tempfile.TemporaryDirectory() as tmp:
        assert Repo(tmp, None).run() == (0, "plan advice: none (agy is not installed)\n")


def test_the_other_engine_gives_the_advice_at_high_effort():
    """A writer never advises on its own plan: Gemini looks at Claude's, Opus at a Gemini lane's."""
    for env, model in (({}, "gemini-4-neon"), ({"CLAUDECODE": None}, "claude-opus-5-5"), ({"RUN_ENGINE": "agy"}, "claude-opus-5-5"),
                       ({"CLAUDECODE": None, "RUN_ENGINE": "codex"}, "gemini-4-neon")):
        with tempfile.TemporaryDirectory() as tmp:
            r = Repo(tmp, "echo finding")
            assert r.run(**env) == (0, "finding\n")
            assert f"--model={model}-high --effort=high " in (r.root / "calls").read_text(), (env, model)


def test_opus_is_the_newest_agy_lists():
    """No pinned release: the version decides, not the order of the list, and only a high-effort Opus counts."""
    names = ["claude-opus-5-10-high", "claude-opus-5-6-high", "claude-opus-5-11-low", "claude-sonnet-6-high", "gemini-4-neon-high"]
    for listed, model in ((names, "claude-opus-5-10-high"), (["claude-opus-6-high", *names], "claude-opus-6-high")):
        with tempfile.TemporaryDirectory() as tmp:
            r = Repo(tmp, "echo finding")
            r.models(*listed)
            assert r.run(CLAUDECODE=None) == (0, "finding\n")
            assert f"--model={model} " in (r.root / "calls").read_text()


def test_no_opus_in_agy_goes_to_the_claude_subscription():
    with tempfile.TemporaryDirectory() as tmp:
        r = Repo(tmp, "echo from agy", claude="echo from claude")
        r.models("gemini-4-neon-high")
        assert r.run(CLAUDECODE=None) == (0, "from claude\n") and r.calls() == 0


def test_opus_falls_back_to_the_claude_subscription():
    """When Antigravity fails or has under a tenth of its week left. Gemini has no fallback: a Claude answer about
    Claude's own plan is not the other engine's."""
    for agy, opus_left in (("exit 7", 50), ("echo from agy", 9)):
        with tempfile.TemporaryDirectory() as tmp:
            r = Repo(tmp, agy, claude="echo from claude")
            r.usage(gemini=5, opus=opus_left)
            assert r.run(CLAUDECODE=None) == (0, "from claude\n")
            sent = (r.root / "claude-calls").read_text()
            assert "--safe-mode" in sent and "--tools Read,Grep,Glob" in sent, sent
            assert r.run() == (0, "plan advice: none (Gemini Models: 5% of the week left)\n")
            assert (r.root / "claude-calls").read_text() == sent
    with tempfile.TemporaryDirectory() as tmp:
        r = Repo(tmp, "echo from agy", claude="echo from claude")
        assert r.run(CLAUDECODE=None) == (0, "from agy\n") and not (r.root / "claude-calls").exists()



def test_the_adviser_is_not_the_run():
    # The run's Stop guard holds any session that carries the run's marker, so an
    # adviser that inherited it sat out its whole timeout after answering.
    with tempfile.TemporaryDirectory() as tmp:
        r = Repo(tmp, 'echo "run=${OVERNIGHT_SEQUENCER_RUN:-unset} conv=${ANTIGRAVITY_CONVERSATION_ID:-unset}"')
        assert r.run(OVERNIGHT_SEQUENCER_RUN="1", ANTIGRAVITY_CONVERSATION_ID="c") == (0, "run=unset conv=unset\n")


if __name__ == "__main__":
    for name, fn in sorted(globals().items()):
        if name.startswith("test_"):
            fn()
            print("PASS", name)
