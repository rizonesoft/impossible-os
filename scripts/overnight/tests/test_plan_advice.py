#!/usr/bin/env python3
"""scripts/plan-advice.sh: one look at a section's plan by the other engine, which never holds the run."""
import pathlib
import shutil
import subprocess
import tempfile
import time

ROOT = pathlib.Path(__file__).resolve().parents[3]


class Repo:
    def __init__(self, tmp, agy):
        self.root = pathlib.Path(tmp)
        (self.root / "scripts").mkdir()
        shutil.copy(ROOT / "scripts" / "plan-advice.sh", self.root / "scripts")
        self.bin = self.root / "bin"
        self.bin.mkdir()
        if agy is not None:
            fake = self.bin / "agy"
            fake.write_text(f"#!/bin/sh\n[ \"$1\" = usage ] && {{ cat {self.root}/usage; exit; }}\necho \"$@\" >> {self.root}/calls\n{agy}\n")
            fake.chmod(0o755)

    def usage(self, **left):
        (self.root / "usage").write_text("".join(
            f"{pool}\tWeekly Limit Remaining\t{n}%\tx\n{pool}\tFive Hour Limit Remaining\t0%\tx\n"
            for pool, n in (("Gemini Models", left["gemini"]), ("Claude and GPT models", left["opus"]))))

    def run(self, todo="todo/x/TODO-01-a.md", **env):
        base = {"PATH": f"{self.bin}:/usr/bin:/bin", "HOME": str(self.root), "CLAUDECODE": "1"}
        done = subprocess.run(["bash", str(self.root / "scripts" / "plan-advice.sh"), todo, "3"],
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


def test_the_other_engine_gives_the_advice():
    """A writer never advises on its own plan: Gemini looks at Claude's, Opus at a Gemini lane's."""
    for env, model in (({}, "gemini-4-neon-medium"), ({"CLAUDECODE": None}, "claude-opus-5-5-medium"),
                       ({"RUN_ENGINE": "agy"}, "claude-opus-5-5-medium"),
                       ({"PLAN_ADVICE_EFFORT": "high"}, "gemini-4-neon-high")):
        with tempfile.TemporaryDirectory() as tmp:
            r = Repo(tmp, "echo finding")
            assert r.run(**env) == (0, "finding\n")
            assert f"--model={model} " in (r.root / "calls").read_text(), (env, model)


def test_kernel_and_boot_sections_ask_at_high_effort():
    for domain, effort in (("02-kernel-core", "high"), ("01-boot-platform", "high"), ("03-memory-concurrency", "high"),
                           ("08-graphics-ui", "medium"), ("01-interface", "medium")):
        with tempfile.TemporaryDirectory() as tmp:
            r = Repo(tmp, "echo finding")
            r.run(todo=f"todo/{domain}/TODO-01-a.md")
            assert f"--model=gemini-4-neon-{effort} --effort={effort} " in (r.root / "calls").read_text(), domain


def test_the_last_tenth_of_an_allowance_is_kept():
    with tempfile.TemporaryDirectory() as tmp:
        r = Repo(tmp, "echo finding")
        r.usage(gemini=10, opus=9)
        assert r.run(CLAUDECODE=None) == (0, "plan advice: none (Claude and GPT models: 9% of the week left)\n")
        assert r.calls() == 0
        assert r.run() == (0, "finding\n")


def test_high_effort_is_kept_beside_the_medium_answer():
    with tempfile.TemporaryDirectory() as tmp:
        r = Repo(tmp, "echo $1")
        assert r.run()[1] == "--model=gemini-4-neon-medium\n"
        assert r.run(PLAN_ADVICE_EFFORT="high")[1] == "--model=gemini-4-neon-high\n"
        assert r.run()[1] == "--model=gemini-4-neon-medium\n"
        rc, out = r.run(PLAN_ADVICE_EFFORT="max")
        assert rc == 0 and "none" in out and r.calls() == 2


if __name__ == "__main__":
    for name, fn in sorted(globals().items()):
        if name.startswith("test_"):
            fn()
            print("PASS", name)
