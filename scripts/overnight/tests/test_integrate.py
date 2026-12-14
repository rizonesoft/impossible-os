"""The scripted integrator's shadow cycle and record (scripts/overnight/integrate.py)."""
from __future__ import annotations

import argparse
import hashlib
import json
import time
import os
import shutil
import subprocess
import zlib
import sys
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(ROOT / "scripts" / "overnight"))
sys.path.insert(0, str(ROOT / "scripts"))

import integrate  # noqa: E402
import lane_bus  # noqa: E402
import lanes  # noqa: E402

REAL_LANE_WORKTREES = integrate.lane_worktrees


def git(cwd: Path, *args: str) -> str:
    return subprocess.run(["git", "-C", str(cwd), *args], check=True, capture_output=True, text=True,
                          timeout=60).stdout.strip()


def commit(repo: Path, files: dict[str, str | None], msg: str) -> str:
    for name, text in files.items():
        p = repo / name
        if text is None:
            p.unlink()
            git(repo, "rm", "-q", "--cached", name)
            continue
        p.parent.mkdir(parents=True, exist_ok=True)
        p.write_text(text)
        git(repo, "add", name)
    git(repo, "commit", "-qm", msg)
    return git(repo, "rev-parse", "HEAD")


@pytest.fixture
def fx(tmp_path, monkeypatch):
    for name in integrate.GIT_ENV + integrate.IDENTITY_ENV:
        monkeypatch.delenv(name, raising=False)
    monkeypatch.setenv("XDG_STATE_HOME", str(tmp_path / "state"))
    origin = tmp_path / "origin.git"
    subprocess.run(["git", "init", "-q", "--bare", "-b", "main", str(origin)], check=True, timeout=60)
    repo = tmp_path / "primary"
    subprocess.run(["git", "init", "-q", "-b", "main", str(repo)], check=True, timeout=60)
    git(repo, "config", "user.name", "Fixture")
    git(repo, "config", "user.email", "fixture@example.invalid")
    git(repo, "remote", "add", "origin", str(origin))
    base0 = commit(repo, {"docs/x.md": "one\n", "src/kernel/a.c": "int a;\n", "scripts/t.sh": "echo\n"}, "base")
    git(repo, "push", "-q", "origin", "main")
    monkeypatch.setattr(integrate, "lane_worktrees", lambda repo: [])
    bind_bus(repo)
    state = integrate.state_dir()
    return {"repo": repo, "origin": origin, "base0": base0, "state": state, "wt": tmp_path / "integrator",
            "tmp": tmp_path, "n": [0]}


def bind_bus(repo: Path) -> None:
    """The bus belongs to this clone, as lanes.py records it."""
    bus = lanes.bus_dir()
    bus.mkdir(parents=True, exist_ok=True)
    common = git(repo, "rev-parse", "--path-format=absolute", "--git-common-dir")
    (bus / "repo.json").write_text(json.dumps({"common_dir": str(Path(common).resolve())}))


def handoff(fx, hid: str, files: dict[str, str | None], base: str | None = None) -> dict:
    """A worker branch from `base` (default base0) carrying `files`, as a ready handoff record."""
    repo = fx["repo"]
    base = base or fx["base0"]
    cur = git(repo, "rev-parse", "HEAD")
    git(repo, "checkout", "-q", "--detach", base)
    head = commit(repo, files, f"handoff {hid}")
    git(repo, "checkout", "-q", "main" if cur == git(repo, "rev-parse", "main") else cur)
    fx["n"][0] += 1
    return {"id": hid, "state": "ready", "base_sha": base, "head_sha": head, "commits": [head],
            "todo_file": "todo/00-infrastructure/TODO-99-fixture.md", "section": fx["n"][0],
            "created_at": float(fx["n"][0])}


def advance_main(fx, files: dict[str, str]) -> str:
    sha = commit(fx["repo"], files, "main moves")
    git(fx["repo"], "push", "-q", "origin", "main")
    return sha


class Checks:
    """A stand-in for run-artifact: a check fails when the candidate holds a file the rule names."""

    def __init__(self, fx, rule=None, write=None, raise_on=None):
        self.fx, self.rule, self.write, self.raise_on = fx, rule, write, raise_on
        self.seen: list[set[str]] = []
        self._labels: set[str] = set()

    def __call__(self, argv, cwd, timeout):
        label = argv[argv.index("scripts/overnight/run-artifact.sh") + 1].removeprefix("verify-")
        self._labels.add(label)
        if self.raise_on and self.raise_on(label):
            raise subprocess.TimeoutExpired(argv, timeout)
        if self.write:
            self.write(Path(cwd), label)
        fail = bool(self.rule and self.rule(Path(cwd), label))
        env = {"label": f"verify-{label}", "exit": 1 if fail else 0, "state": "complete", "log": f"/x/{label}.log"}
        return subprocess.CompletedProcess(argv, 0, json.dumps(env), "")

    def cycle(self, sandbox=()):
        self.seen.append(self._labels)
        self._labels = set()
        return integrate.Cycle(self.fx["repo"], self.fx["wt"], self.fx["state"], list(sandbox), runner=self)


def verdicts(made):
    return {o["handoff"]: (o["verdict"], o["reason"]) for o in made}


def test_one_shadow_cycle_rejects_a_conflict_fails_a_breaker_and_lands_the_clean_one(fx):
    c = handoff(fx, "C", {"docs/x.md": "theirs\n"})
    f = handoff(fx, "F", {"scripts/BROKEN": "x\n"})
    ok = handoff(fx, "L", {"docs/new.md": "new\n"})
    advance_main(fx, {"docs/x.md": "ours\n"})
    bus = lanes.bus_dir()
    bus.mkdir(parents=True, exist_ok=True)
    (bus / "handoffs.json").write_text(json.dumps({"version": 1, "handoffs": {}}))
    before = {p.name: p.read_bytes() for p in bus.iterdir() if p.is_file()}
    origin_tip = git(fx["origin"], "rev-parse", "main")
    checks = Checks(fx, rule=lambda wt, label: (wt / "scripts" / "BROKEN").exists())
    made = checks.cycle().run([c, f, ok])
    assert verdicts(made) == {"C": ("reject", "conflict"), "F": ("fail", "check"), "L": ("land", "checks green")}
    assert [o for o in made if o["handoff"] == "L"][0]["solo"] is True
    assert {p.name: p.read_bytes() for p in bus.iterdir() if p.is_file()} == before
    assert git(fx["origin"], "rev-parse", "main") == origin_tip


def test_an_interaction_pair_gives_no_individual_fail_and_stays_eligible(fx):
    a = handoff(fx, "A", {"docs/a.md": "a\n"})
    b = handoff(fx, "B", {"docs/b.md": "b\n"})
    checks = Checks(fx, rule=lambda wt, label: (wt / "docs/a.md").exists() and (wt / "docs/b.md").exists())
    made = checks.cycle().run([a, b])
    assert verdicts(made) == {"B": ("interaction", "fails only with earlier picks"), "A": ("land", "checks green")}
    again = checks.cycle().run([a, b])                             # interaction is not conclusive: B is picked again
    assert verdicts(again) == {"B": ("land", "checks green")} and again[0]["solo"] is True


def test_a_conflict_only_with_an_earlier_pick_is_an_interaction(fx):
    a = handoff(fx, "A", {"docs/x.md": "a-version\n"})
    b = handoff(fx, "B", {"docs/x.md": "b-version\n"})
    made = Checks(fx).cycle().run([a, b])
    assert verdicts(made)["B"] == ("interaction", "conflicts only with an earlier pick")


def test_cancelling_boot_edits_still_select_the_boot_checks(fx):
    h1 = handoff(fx, "H1", {"src/kernel/a.c": "int a = 1;\n", "docs/n.md": "n\n"})
    h2 = handoff(fx, "H2", {"src/kernel/a.c": "int a;\n"}, base=h1["head_sha"])
    checks = Checks(fx)
    checks.cycle().run([h1, h2])
    assert "smoke-matrix" in checks._labels


def test_a_cross_tier_rename_out_of_the_kernel_selects_boot(fx):
    repo = fx["repo"]
    git(repo, "checkout", "-q", "--detach", fx["base0"])
    git(repo, "mv", "src/kernel/a.c", "docs/a.c.md")
    git(repo, "commit", "-qm", "rename")
    head = git(repo, "rev-parse", "HEAD")
    git(repo, "checkout", "-q", "main")
    h = {"id": "R", "state": "ready", "base_sha": fx["base0"], "head_sha": head, "commits": [head],
         "todo_file": "t", "section": 1, "created_at": 1.0}
    checks = Checks(fx)
    checks.cycle().run([h])
    assert "smoke-matrix" in checks._labels


@pytest.mark.parametrize("kind", ["tracked", "untracked-source", "ignored-source", "cache-source", "build-output"])
def test_a_check_that_changes_the_candidate_makes_it_inconclusive(fx, kind):
    h = handoff(fx, "H", {"docs/n.md": "n\n"})
    exclude = Path(git(fx["repo"], "rev-parse", "--git-common-dir").strip(), "info", "exclude")
    if not exclude.is_absolute():
        exclude = fx["repo"] / exclude
    exclude.parent.mkdir(parents=True, exist_ok=True)
    exclude.write_text("build/\n__pycache__/\n.pytest_cache/\n")              # the repository's own ignore rules

    def write(wt, label):
        if label == "lint":
            if kind == "tracked":
                (wt / "docs/x.md").write_text("edited by a check\n")
            elif kind == "untracked-source":
                (wt / "src/kernel/fixture.c").write_text("int missing_symbol;\n")
            elif kind == "ignored-source":                        # the build finds sources with find
                (wt / "src/kernel/build").mkdir(parents=True, exist_ok=True)
                (wt / "src/kernel/build/generated.c").write_text("int missing_symbol;\n")
            elif kind == "cache-source":                          # an ignored cache name under src/ too
                (wt / "src/kernel/__pycache__").mkdir(parents=True, exist_ok=True)
                (wt / "src/kernel/__pycache__/generated.c").write_text("int missing_symbol;\n")
            else:                                                 # outputs a check is expected to leave
                (wt / "build").mkdir(exist_ok=True)
                (wt / "build/kernel.exe").write_text("x\n")
                (wt / ".pytest_cache").mkdir(exist_ok=True)
                (wt / ".pytest_cache/x").write_text("x\n")

    cyc = Checks(fx, write=write).cycle()
    made = cyc.run([h])
    if kind == "build-output":
        assert verdicts(made)["H"][0] == "land"
    else:
        assert verdicts(made) == {"H": ("inconclusive", "the check changed the candidate")}
    cyc.run([])                                                   # the next cycle starts from a clean tree
    assert not (fx["wt"] / "src/kernel/build").exists() and not (fx["wt"] / "build").exists()


def test_an_inconclusive_run_is_retried_on_the_same_base_and_counts_once(fx):
    h = handoff(fx, "H", {"docs/n.md": "n\n"})
    first = Checks(fx, raise_on=lambda label: label == "lint").cycle().run([h])
    assert verdicts(first)["H"][0] == "inconclusive" and verdicts(first)["H"][1].startswith("stopped")
    second = Checks(fx).cycle().run([h])
    assert verdicts(second)["H"][0] == "land"
    assert Checks(fx).cycle().run([h]) == []                       # conclusive on this base: not picked again
    landed = {"H": dict(h, state="landed", pre_integration_main_sha=second[0]["base"], landing_mode="verified")}
    rows = integrate.compare(integrate.read_observations(fx["state"]), landed)["rows"]
    assert [r["result"] for r in rows] == ["agree"]


def test_without_bwrap_no_check_runs(fx):
    h = handoff(fx, "H", {"docs/n.md": "n\n"})
    checks = Checks(fx)
    cyc = integrate.Cycle(fx["repo"], fx["wt"], fx["state"], None, runner=checks)
    assert verdicts(cyc.run([h]))["H"][0] == "inconclusive"
    assert checks._labels == set()


def test_an_attended_worktree_and_a_primary_subdirectory_are_never_reset(fx):
    repo = fx["repo"]
    attended = fx["tmp"] / "attended"
    git(repo, "worktree", "add", "-q", "-b", "attended", str(attended), "main")
    (attended / "docs/x.md").write_text("tracked edit\n")
    (attended / "untracked.txt").write_text("keep me\n")
    tip = git(repo, "rev-parse", "attended")
    h = handoff(fx, "H", {"docs/n.md": "n\n"})
    for wt in (attended, repo / "docs"):
        cyc = integrate.Cycle(repo, wt, fx["state"], [], runner=Checks(fx))
        with pytest.raises(integrate.Refused):
            cyc.run([h])
    assert (attended / "docs/x.md").read_text() == "tracked edit\n"
    assert (attended / "untracked.txt").read_text() == "keep me\n"
    assert git(repo, "rev-parse", "attended") == tip
    assert (repo / "docs/x.md").read_text() == "one\n"


def test_a_worktree_without_the_marker_is_refused(fx):
    other = fx["tmp"] / "other"
    git(fx["repo"], "worktree", "add", "-q", "--detach", str(other), "main")
    assert "marker" in integrate.ownership_problem(fx["repo"], other)


def test_main_clears_an_inherited_index_and_hides_shadow_commits_from_hooks(fx, monkeypatch):
    repo = fx["repo"]
    hooks = fx["tmp"] / "repo-hooks"
    hooks.mkdir()
    receipt = fx["tmp"] / "receipt"
    (hooks / "post-commit").write_text(f"#!/bin/sh\necho \"$CLAUDE_CODE_SESSION_ID\" >> {receipt}\n")
    (hooks / "post-commit").chmod(0o755)
    h = handoff(fx, "H", {"docs/n.md": "n\n"})
    git(repo, "config", "core.hooksPath", str(hooks))
    (repo / "docs/x.md").write_text("staged only\n")
    git(repo, "add", "docs/x.md")
    (repo / "docs/x.md").write_text("then edited again\n")
    index = repo / ".git" / "index"
    bus = lanes.bus_dir()
    bus.mkdir(parents=True, exist_ok=True)
    (bus / "handoffs.json").write_text(json.dumps({"version": 1, "handoffs": {"H": h}}))
    before = index.read_bytes()
    monkeypatch.setenv("GIT_INDEX_FILE", str(index))
    monkeypatch.setenv("CLAUDE_CODE_SESSION_ID", "session-under-test")
    monkeypatch.setattr(integrate, "sandbox_argv", lambda repo, wt, state=None: None)
    monkeypatch.chdir(repo)
    assert integrate.main(["cycle", "--worktree", str(fx["wt"])]) == 0
    assert index.read_bytes() == before
    assert not receipt.exists()


def test_live_mode_is_refused_until_the_record_passes(fx, monkeypatch):
    monkeypatch.chdir(fx["repo"])
    assert integrate.main(["cycle", "--live"]) == integrate.EXIT_REFUSED


def test_a_second_instance_exits_busy(fx, monkeypatch):
    monkeypatch.chdir(fx["repo"])
    with integrate.single_instance(fx["state"]):
        assert integrate.main(["cycle", "--worktree", str(fx["wt"])]) == integrate.EXIT_BUSY


def H(name: str) -> str:
    """A stand-in object id for a named commit."""
    return hashlib.sha1(name.encode()).hexdigest()


def _obs(hid, verdict, base="B", solo=True, reason="checks green"):
    rec = {"handoff": hid, "head_sha": H(f"h-{hid}"), "base": H(base), "verdict": verdict, "solo": solo,
           "reason": reason, "members": [hid]}
    if verdict == "land":
        rec["integration_read"] = {"verdict": "fit"}
    return rec


def _ho(hid, state, base="B", mode="verified", **extra):
    return {hid: {"head_sha": H(f"h-{hid}"), "state": state, "pre_integration_main_sha": H(base), "landing_mode": mode,
                  **extra}}


def test_the_record_passes_at_ten_agreements_and_not_with_one_unresolved_rejection():
    obs = [_obs(f"h{i}", "land") for i in range(10)]
    hos = {}
    for i in range(10):
        hos.update(_ho(f"h{i}", "landed"))
    assert integrate.compare(obs, hos)["passes"] is True
    obs.append(_obs("r", "land", base="B2"))
    hos["r"] = {"head_sha": H("h-r"), "state": "rejected", "reject_main_sha": H("B3")}
    rec = integrate.compare(obs, hos)
    assert rec["passes"] is False and [r["result"] for r in rec["disagreements"]] == ["unresolved"]


def test_the_comparison_rules():
    cases = [
        (_obs("a", "land", solo=False), _ho("a", "landed", mode="adapted"), "uncounted"),
        (_obs("b", "land", solo=False), _ho("b", "landed"), "agree"),
        (_obs("c", "reject", reason="conflict"), _ho("c", "landed", mode="adapted"), "stricter"),
        (_obs("d", "reject", reason="conflict"), _ho("d", "landed"), "disagree"),
        (_obs("e", "fail", reason="unknown-path"), _ho("e", "landed"), "stricter"),
        (_obs("f", "fail", reason="check"), _ho("f", "landed"), "disagree"),
        (_obs("g", "land"), _ho("g", "rejected"), "disagree"),
        (_obs("h", "fail", reason="check"), _ho("h", "rejected"), "agree"),
        (_obs("i", "land", base="old"), _ho("i", "landed"), "uncounted"),
    ]
    for o, h, want in cases:
        rows = integrate.compare([o], h)["rows"]
        assert [r["result"] for r in rows] == [want], (o, h)


def test_an_unknown_path_excuses_only_the_checks_its_escalation_added():
    added = integrate.escalation_labels(["weird/blob.bin", "docs/a.md"], ROOT)
    assert {"build", "smoke-matrix"} <= added and "lint" not in added
    assert integrate.escalation_labels(["docs/a.md"], ROOT) == set()


def _bwrap_works() -> bool:
    if not shutil.which("bwrap"):
        return False
    return subprocess.run(["bwrap", "--dev-bind", "/", "/", "true"], capture_output=True, timeout=30).returncode == 0


@pytest.mark.skipif(not _bwrap_works(), reason="bwrap is missing or cannot create a namespace on this host")
def test_a_sandboxed_check_cannot_write_the_bus_or_the_primary_checkout(fx, monkeypatch, tmp_path_factory):
    repo, wt, tmp = fx["repo"], fx["wt"], fx["tmp"]
    (repo / ".conclave").mkdir()
    shutil.copy(ROOT / ".conclave" / "lanes.toml", repo / ".conclave" / "lanes.toml")
    monkeypatch.setattr(integrate, "lane_worktrees", REAL_LANE_WORKTREES)
    sibling = tmp / "impossible-os-lane-1"                 # where the real map puts lane-1, found by discovery
    git(repo, "worktree", "add", "-q", "--detach", str(sibling), "main")
    git(repo, "remote", "add", "mirror", "../origin.git")  # a relative local remote
    git(repo, "config", "--add", "remote.origin.pushurl", str(fx["origin"]))
    ssh_ran = wt / "ssh-ran"                                   # writable inside the sandbox, so a started ssh shows
    git(repo, "config", "core.sshCommand", f"touch {ssh_ran}; false")
    integrate.ensure_worktree(repo, wt, integrate.fetch_base(repo, wt))
    git(repo, "config", "core.repositoryformatversion", "1")
    git(repo, "config", "extensions.worktreeConfig", "true")
    leak = f'[remote "origin"]\n\tpushurl = {fx["origin"]}\n[http]\n\textraHeader = Authorization: secret\n'
    for tree in (repo, sibling):
        (Path(git(tree, "rev-parse", "--absolute-git-dir")) / "config.worktree").write_text(leak)
    bus = lanes.bus_dir()
    (bus / "handoffs.json").write_text("{}")
    home, xdg = tmp / "home", tmp / "xdg"
    (home / ".ssh").mkdir(parents=True)
    (home / "inc.gitconfig").write_text(f'[remote "origin"]\n\tpushurl = {fx["origin"]}\n'
                                        '[http]\n\textraHeader = Authorization: secret\n')
    (home / ".gitconfig").write_text('[merge]\n\tconflictstyle = zdiff3\n[alias]\n\tintegratortest = status\n'
                                     f'[includeIf "gitdir:/"]\n\tpath = {home / "inc.gitconfig"}\n')
    monkeypatch.setenv("HOME", str(home))
    (home / ".ssh" / "id").write_text("secret\n")
    (home / ".netrc").write_text("machine example.invalid login op password secret\n")
    (home / ".config" / "git").mkdir(parents=True)               # the store's default when XDG is unset
    (home / ".config" / "git" / "credentials").write_text("https://op:secret@example.invalid\n")
    (xdg / "gh").mkdir(parents=True)
    (xdg / "gh" / "hosts.yml").write_text("token\n")
    monkeypatch.setenv("XDG_CONFIG_HOME", str(xdg))
    state = fx["state"]
    state.mkdir(parents=True, exist_ok=True)
    (state / "observations.json").write_text("")
    argv = integrate.sandbox_argv(repo, wt, home=home, state=state)
    (wt / "cfg").mkdir()                                         # a HOME a check points somewhere else
    fixture = tmp_path_factory.mktemp("fixture-push")          # a check's own fixture, outside the checkouts
    push_fixture = (f"git init -q --bare -b main {fixture / 'f.git'} && git init -q -b main {fixture / 'f'} && "
                    f"git -C {fixture / 'f'} -c user.name=f commit -q --allow-empty -m f && "
                    f"git -C {fixture / 'f'} remote add origin {fixture / 'f.git'} && "
                    f"git -C {fixture / 'f'} push -q origin main && echo pushed > {wt / 'fixture'}")
    helper = tmp / "impossible-os-lane-5"                  # a helper lane started after the sandbox was planned
    git(repo, "worktree", "add", "-q", "--detach", str(helper), "main")
    script = (f"echo x > {bus / 'handoffs.json'}; echo x > {repo / 'docs/x.md'}; echo x > {sibling / 'docs/x.md'}; "
              f"echo x > {helper / 'docs/x.md'}; echo x >> {state / 'observations.json'}; "
              f"cat {home / '.ssh/id'} {xdg / 'gh/hosts.yml'} {home / '.netrc'} > {wt / 'creds'}; "
              f"env -i HOME={home} cat {home / '.config/git/credentials'} >> {wt / 'creds'}; "
              f"git -C {wt} push -q origin HEAD:refs/heads/from-a-check; "
              f"git -C {wt} push -q mirror HEAD:refs/heads/from-a-check; "
              f"git -C {wt} remote > {wt / 'remotes'}; git -C {wt} config user.name > {wt / 'name'}; "
              f"git -C {wt} config --get-all http.extraHeader > {wt / 'auth'}; "
              f"git -C {wt} config merge.conflictstyle > {wt / 'email'}; "
              f"git -C {wt} config alias.integratortest >> {wt / 'email'}; ({push_fixture}); "
              f"printf '[alias]\\n\\tleak = x\\n' > {wt / 'cfg/.gitconfig'}; "
              f"HOME={wt / 'cfg'} git -C {wt} config alias.leak >> {wt / 'email'}; "
              f"env -i HOME={home} PATH=\"$PATH\" git -C {wt} config --get-all remote.origin.pushurl > {wt / 'fresh'}; "
              f"env -i HOME={home} PATH=\"$PATH\" git -C {wt} config merge.conflictstyle >> {wt / 'fresh'}; "
              f"for t in {repo} {sibling}; do git -C $t config --get-all remote.origin.pushurl; "
              f"git -C $t config --get-all http.extraHeader; done > {wt / 'trees'}; "
              f"git -C {wt} push -q ssh://git@example.invalid/x.git HEAD:refs/heads/x; "
              f"git -C {wt} -c core.sshCommand='touch {ssh_ran}' push -q ssh://git@example.invalid/x.git HEAD; "
              f"echo ok > {wt / 'inside.txt'}; true")
    subprocess.run(integrate.check_env() + argv + ["sh", "-c", script], capture_output=True, timeout=60)
    assert (bus / "handoffs.json").read_text() == "{}"
    for tree in (repo, sibling, helper):
        assert (tree / "docs/x.md").read_text() == "one\n", tree
    assert (state / "observations.json").read_text() == ""
    assert (wt / "creds").read_text() == ""
    assert subprocess.run(["git", "-C", str(fx["origin"]), "rev-parse", "--verify", "-q", "from-a-check"],
                          capture_output=True, timeout=60).returncode != 0
    assert (wt / "remotes").read_text() == "" and (wt / "name").read_text() == "Fixture\n"
    assert (wt / "auth").read_text() == "" and (wt / "email").read_text() == ""
    assert (wt / "fixture").read_text() == "pushed\n"
    assert (wt / "fresh").read_text() == ""                  # no global config, even for a fresh child
    assert (wt / "trees").read_text() == ""                   # no checkout's config.worktree is read
    assert not ssh_ran.exists()                               # no ssh transport starts, from config or a flag
    assert (wt / "inside.txt").read_text() == "ok\n"


def test_the_candidate_config_keeps_settings_and_drops_every_remote(tmp_path):
    cfg = tmp_path / "config"
    cfg.write_text('[core]\n\tbare = false\n[remote "origin"]\n\turl = ../o.git\n\tpushurl = /x\n'
                   '[url "/mirror"]\n\tinsteadOf = gh:\n[http "https://example.invalid"]\n\textraHeader = A: b\n'
                   '[branch "lane/x.y"]\n\tremote = origin\n[user]\n\tname = "Fix \\"q\\" ture"\n'
                   '[include]\n\tpath = /elsewhere\n[core]\n\tfilemode\n\tsymlinks =\n')
    out = tmp_path / "out"
    out.write_text(integrate.candidate_config(["--file", str(cfg)]))
    got = subprocess.run(["git", "config", "--file", str(out), "--list"], capture_output=True, text=True,
                         timeout=30, check=True).stdout.splitlines()
    assert got[:2] == ["core.bare=false", 'user.name=Fix "q" ture'] and "branch." not in " ".join(got)
    for key in ("core.filemode", "core.symlinks"):                # a bare boolean is true, an empty one false
        before, after = (subprocess.run(["git", "config", "--file", str(f), "--bool", key], capture_output=True,
                                        text=True, timeout=30).stdout for f in (cfg, out))
        assert before == after, key
    assert "include.path" not in " ".join(got)


def test_the_check_environment_drops_inherited_switches_and_credentials():
    env = integrate.check_env({"PATH": "/bin", "SKIP_LINT_TAUTOLOGY": "1", "GH_TOKEN": "t", "BOSUN_X": "y"})
    joined = " ".join(env)
    assert env[:2] == ["env", "-i"] and "PATH=/bin" in env and "BOSUN_X=y" in env
    assert "SKIP_LINT_TAUTOLOGY" not in joined and "GH_TOKEN" not in joined
    assert "GIT_CONFIG_KEY_0=credential.helper" in env and "pushurl" not in joined


# ------------------------------------------------------------------------------------- round 1 regressions

def test_planning_reads_the_candidate_manifest_as_data_and_never_runs_its_matcher(fx):
    sentinel = fx["tmp"] / "matcher-ran"
    h = handoff(fx, "H", {"scripts/overnight/control-plane-match.sh": f"#!/bin/sh\ntouch {sentinel}\nexit 0\n",
                          "scripts/overnight/control-plane-manifest.txt": "scripts/overnight/runner.py\n",
                          "scripts/overnight/runner.py": "x = 1\n"})
    checks = Checks(fx)
    made = checks.cycle().run([h])
    assert not sentinel.exists()
    assert "runner-suite" in checks._labels and verdicts(made)["H"][0] == "land"


def test_a_lane_map_that_cannot_be_read_refuses_the_cycle(fx):
    (fx["repo"] / ".conclave").mkdir()
    (fx["repo"] / ".conclave" / "lanes.toml").write_text("[lane.main\nthis is not toml")
    with pytest.raises(integrate.Refused):
        REAL_LANE_WORKTREES(fx["repo"])


def test_fixture_pushes_inside_a_check_still_reach_their_own_remote(fx):
    tmp = fx["tmp"]
    subprocess.run(["git", "init", "-q", "--bare", "-b", "main", str(tmp / "f.git")], check=True, timeout=60)
    subprocess.run(["git", "init", "-q", "-b", "main", str(tmp / "f")], check=True, timeout=60)
    script = (f"cd {tmp / 'f'} && git -c user.name=f -c user.email=f@x.invalid commit -q --allow-empty -m f && "
              f"git remote add origin {tmp / 'f.git'} && git push -q origin main")
    r = subprocess.run(integrate.check_env() + ["sh", "-c", script], capture_output=True, text=True, timeout=60)
    assert r.returncode == 0, r.stderr
    assert git(tmp / "f.git", "rev-parse", "main")


def test_a_failure_the_base_already_has_is_never_the_handoffs(fx):
    advance_main(fx, {"src/kernel/broken.c": "x\n"})
    h = handoff(fx, "H", {"src/kernel/a.c": "int a = 2;\n"})
    rule = lambda wt, label: label == "build" and (wt / "src/kernel/broken.c").exists()  # noqa: E731
    made = Checks(fx, rule=rule).cycle().run([h])
    v, why = verdicts(made)["H"]
    assert v == "inconclusive" and "base alone is not green on build" in why


def test_a_solo_run_failing_another_check_does_not_confirm_the_batch_failure(fx):
    a = handoff(fx, "A", {"docs/a.md": "a\n"})
    b = handoff(fx, "B", {"docs/b.md": "b\n"})

    def rule(wt, label):
        both, only_b = (wt / "docs/a.md").exists() and (wt / "docs/b.md").exists(), not (wt / "docs/a.md").exists()
        return (label == "lint" and both) or (label == "plan" and only_b and (wt / "docs/b.md").exists())

    made = Checks(fx, rule=rule).cycle().run([a, b])
    v, why = verdicts(made)["B"]
    assert v == "inconclusive" and "not the batch's lint" in why


def test_a_pick_failing_without_a_conflict_is_inconclusive(fx):
    h = handoff(fx, "H", {"docs/n.md": "n\n"})
    h["commits"] = ["0" * 40]
    made = Checks(fx).cycle().run([h])
    assert verdicts(made)["H"][0] == "inconclusive"


def test_a_check_that_checks_out_another_commit_makes_the_candidate_inconclusive(fx):
    h = handoff(fx, "H", {"docs/n.md": "n\n"})

    def write(wt, label):
        if label == "lint":
            git(wt, "checkout", "-q", "--detach", fx["base0"])

    made = Checks(fx, write=write).cycle().run([h])
    assert verdicts(made) == {"H": ("inconclusive", "the check changed the candidate")}


def test_the_base_is_fetched_without_touching_any_checkout_fetch_head(fx):
    repo = fx["repo"]
    attended = fx["tmp"] / "attended"
    git(repo, "worktree", "add", "-q", "-b", "attended", str(attended), "main")
    fetch_heads = [Path(git(d, "rev-parse", "--absolute-git-dir")) / "FETCH_HEAD" for d in (repo, attended)]
    for f in fetch_heads:
        f.write_text("sentinel\n")
    h = handoff(fx, "H", {"docs/n.md": "n\n"})
    with pytest.raises(integrate.Refused):
        integrate.Cycle(repo, attended, fx["state"], [], runner=Checks(fx)).run([h])
    Checks(fx).cycle().run([h])
    assert [f.read_text() for f in fetch_heads] == ["sentinel\n", "sentinel\n"]


def test_a_bus_bound_to_another_clone_is_refused(fx, monkeypatch):
    (lanes.bus_dir() / "repo.json").write_text(json.dumps({"common_dir": "/elsewhere/.git"}))
    (lanes.bus_dir() / "handoffs.json").write_text(json.dumps({"version": 1, "handoffs": {}}))
    monkeypatch.chdir(fx["repo"])
    assert integrate.main(["cycle", "--worktree", str(fx["wt"])]) == integrate.EXIT_REFUSED
    assert integrate.main(["report"]) == integrate.EXIT_REFUSED


def test_an_inherited_url_rewrite_cannot_change_the_base(fx, monkeypatch, capsys):
    other = fx["tmp"] / "other.git"
    subprocess.run(["git", "clone", "-q", "--bare", str(fx["origin"]), str(other)], check=True, timeout=60)
    tip = advance_main(fx, {"docs/moved.md": "m\n"})
    (lanes.bus_dir() / "handoffs.json").write_text(json.dumps({"version": 1, "handoffs": {}}))
    monkeypatch.setenv("GIT_CONFIG_COUNT", "1")
    monkeypatch.setenv("GIT_CONFIG_KEY_0", f"url.{other}.insteadOf")
    monkeypatch.setenv("GIT_CONFIG_VALUE_0", str(fx["origin"]))
    monkeypatch.setattr(integrate, "sandbox_argv", lambda repo, wt, state=None: None)
    monkeypatch.chdir(fx["repo"])
    assert integrate.main(["cycle", "--worktree", str(fx["wt"])]) == 0
    assert json.loads(capsys.readouterr().out)["base"] == tip


def _cmp(state, hos):
    obs, bad = integrate.read_ledger(state)
    return integrate.compare(obs, hos, unreadable=bad)


def test_an_idle_cycle_resets_an_interrupted_candidate(fx):
    repo, wt = fx["repo"], fx["wt"]
    integrate.ensure_worktree(repo, wt, integrate.fetch_base(repo, wt))
    (wt / "docs/x.md").write_text("left by an interrupted check\n")
    (wt / "stray.txt").write_text("x\n")
    assert Checks(fx).cycle().run([]) == []
    assert (wt / "docs/x.md").read_text() == "one\n" and not (wt / "stray.txt").exists()


# ------------------------------------------------------------------------------------- round 2 regressions

def test_a_well_formed_line_missing_its_verdict_is_damaged_evidence(fx):
    state = fx["state"]
    state.mkdir(parents=True, exist_ok=True)
    hos = {}
    for i in range(10):
        hos.update(_ho(f"h{i}", "landed"))
    good = [_obs(f"h{i}", "land") for i in range(10)]
    lost = ({"handoff": "r", "head_sha": H("h-r"), "base": H("B"), "members": ["r"], "solo": True,
                  "reason": "x"})
    integrate.write_ledger(state, good + [lost])
    hos["r"] = {"head_sha": H("h-r"), "state": "rejected", "reject_main_sha": H("B")}
    rec = _cmp(state, hos)
    assert rec["unreadable"] == 1 and rec["passes"] is False


def test_an_inherited_global_config_file_cannot_change_the_base(fx, monkeypatch, capsys):
    other = fx["tmp"] / "other.git"
    subprocess.run(["git", "clone", "-q", "--bare", str(fx["origin"]), str(other)], check=True, timeout=60)
    tip = advance_main(fx, {"docs/moved.md": "m\n"})
    rewrite = fx["tmp"] / "rewrite.gitconfig"
    rewrite.write_text(f'[url "{other}"]\n\tinsteadOf = {fx["origin"]}\n')
    (lanes.bus_dir() / "handoffs.json").write_text(json.dumps({"version": 1, "handoffs": {}}))
    monkeypatch.setenv("GIT_CONFIG_GLOBAL", str(rewrite))
    monkeypatch.setattr(integrate, "sandbox_argv", lambda repo, wt, state=None: None)
    monkeypatch.chdir(fx["repo"])
    assert integrate.main(["cycle", "--worktree", str(fx["wt"])]) == 0
    assert json.loads(capsys.readouterr().out)["base"] == tip


def test_a_prefix_failing_another_check_does_not_name_a_culprit(fx):
    a = handoff(fx, "A", {"docs/a.md": "a\n"})
    b = handoff(fx, "B", {"docs/b.md": "b\n"})

    def rule(wt, label):
        both = (wt / "docs/a.md").exists() and (wt / "docs/b.md").exists()
        return (label == "plan" and both) or (label == "lint" and (wt / "docs/a.md").exists() and not both)

    made = Checks(fx, rule=rule).cycle().run([a, b])
    assert all(v == "inconclusive" for v, _ in verdicts(made).values())
    assert "not the batch's plan" in verdicts(made)["A"][1]


def test_the_escalation_reason_is_read_from_the_suspect_tree_not_the_base(fx):
    advance_main(fx, {"scripts/overnight/control-plane-manifest.txt": "scripts/overnight/runner.py\n"})
    h = handoff(fx, "H", {"scripts/overnight/control-plane-manifest.txt": "weird/\n", "weird/x.bin": "x\n"},
                base=git(fx["repo"], "rev-parse", "main"))
    rule = lambda wt, label: label == "runner-suite" and (wt / "weird/x.bin").exists()  # noqa: E731
    made = Checks(fx, rule=rule).cycle().run([h])
    assert verdicts(made)["H"] == ("fail", "unknown-path")


# ------------------------------------------------------------------------------------- round 3 regressions

@pytest.mark.parametrize("damage", [{"head_sha": None}, {"head_sha": "a"}, {"base": "short"},
                                    {"solo": True, "members": ["r", "x"]}, {"members": ["x"]}])
def test_an_observation_with_no_candidate_identity_or_a_false_solo_is_damaged(fx, damage):
    state = fx["state"]
    state.mkdir(parents=True, exist_ok=True)
    hos = {}
    for i in range(10):
        hos.update(_ho(f"h{i}", "landed"))
    hos["r"] = {"head_sha": H("h-r"), "state": "rejected", "reject_main_sha": H("B")}
    lines = [_obs(f"h{i}", "land") for i in range(10)] + [(dict(_obs("r", "land"), **damage))]
    integrate.write_ledger(state, lines)
    rec = _cmp(state, hos)
    assert rec["unreadable"] == 1 and rec["passes"] is False


@pytest.mark.parametrize("head", [H("h-r") + "0" * 24, "0" + H("h-r")[1:]])
def test_a_recorded_head_that_differs_from_the_bus_blocks_the_pass(head):
    obs = [_obs(f"h{i}", "land") for i in range(10)] + [dict(_obs("r", "land"), head_sha=head)]
    hos = {}
    for i in range(10):
        hos.update(_ho(f"h{i}", "landed"))
    hos["r"] = {"head_sha": H("h-r"), "state": "rejected", "reject_main_sha": H("B")}
    rec = integrate.compare(obs, hos)
    assert rec["passes"] is False and [r["result"] for r in rec["disagreements"]] == ["unresolved"]


def test_a_damaged_head_on_the_deciding_base_is_not_hidden_by_an_earlier_one():
    obs = [_obs(f"h{i}", "land") for i in range(10)]
    obs += [_obs("r", "land", base="earlier"), dict(_obs("r", "fail", reason="check"), head_sha=H("damaged"))]
    hos = {}
    for i in range(11):
        hos.update(_ho(f"h{i}" if i < 10 else "r", "landed"))
    rec = integrate.compare(obs, hos)
    assert rec["passes"] is False and [r["result"] for r in rec["disagreements"]] == ["unresolved"]


def test_a_base_of_the_wrong_width_for_the_repository_is_damaged(fx, monkeypatch):
    state = fx["state"]
    state.mkdir(parents=True, exist_ok=True)
    hos = {}
    for i in range(11):
        hos.update(_ho(f"h{i}", "landed"))
    lines = [_obs(f"h{i}", "land") for i in range(10)]
    lines.append((dict(_obs("h10", "fail", reason="check"), base=hashlib.sha256(b"B").hexdigest())))
    integrate.write_ledger(state, lines)
    monkeypatch.setattr(integrate, "read_handoffs", lambda repo: hos)
    monkeypatch.setattr(integrate, "landing_outcomes", lambda repo, hos, ids, **kw: (set(), {}))   # ledger
    rec = integrate._compare(state, fx["repo"])
    assert rec["unreadable"] == 1 and rec["passes"] is False


def test_the_record_reads_the_ledger_and_the_bus_under_the_cycle_lock(fx, monkeypatch):
    held = []

    def bus(repo):
        try:
            with integrate.single_instance(fx["state"]):
                held.append(False)
        except BlockingIOError:
            held.append(True)                                  # no cycle can append between the two reads
        return {}
    def outcomes(repo, handoffs, ids, tip=None, deadline=None):
        bus(repo)                                              # the landings are read with the lock free
        return set(), {}
    monkeypatch.setattr(integrate, "read_handoffs", bus)
    monkeypatch.setattr(integrate, "landing_outcomes", outcomes)
    integrate._compare(fx["state"], fx["repo"])
    assert held == [True, False]
    with integrate.single_instance(fx["state"]):
        for args in (argparse.Namespace(cmd="report", json=True), argparse.Namespace(cmd="cycle", live=True)):
            assert integrate._main(args, fx["state"], fx["repo"]) == integrate.EXIT_BUSY


# ---------------------------------------------------------------------- the ledger is one sealed document

def _disagreeing_ledger(state):
    hos = {}
    for i in range(11):
        hos.update(_ho(f"h{i}", "landed"))
    records = [_obs(f"h{i}", "land") for i in range(10)] + [_obs("h10", "fail", reason="check")]
    integrate.write_ledger(state, records)
    return records, hos


def _damage(text):
    doc = json.loads(text)
    lost = dict(doc, records=doc["records"][:-1])                       # a record lost, count and hash stale
    recounted = dict(lost, count=len(lost["records"]))                   # and with the count made to agree
    typo = json.loads(text)
    b = typo["records"][-1]["base"]
    typo["records"][-1]["base"] = ("1" if b[0] != "1" else "2") + b[1:]  # one hex digit of a base changed
    body = text.rstrip("\n")                                            # the newline alone is not content
    return [body[:-1], body[:-2], text[:len(text) // 2], "", "   \n",
            json.dumps(lost), json.dumps(recounted), json.dumps(typo)]


def test_any_damage_to_the_ledger_blocks_the_pass_and_is_never_appended_to(fx):
    state = fx["state"]
    _, hos = _disagreeing_ledger(state)
    ledger = state / integrate.LEDGER
    whole = ledger.read_text()
    assert _cmp(state, hos)["passes"] is False and _cmp(state, hos)["unreadable"] == 0
    for damaged in _damage(whole):
        ledger.write_text(damaged)
        rec = _cmp(state, hos)
        assert rec["unreadable"] == 1 and rec["passes"] is False and rec["counted"] == 0, damaged[:60]
        cyc = integrate.Cycle(fx["repo"], fx["wt"], state, [])
        cyc.base = H("B")
        with pytest.raises(integrate.Refused):
            cyc.record({"id": "z", "head_sha": H("h-z")}, "land", "checks green", [{"id": "z"}])
        assert ledger.read_text() == damaged                             # kept for a person, not resealed


def test_a_crash_while_writing_the_ledger_leaves_the_last_whole_document(fx, monkeypatch):
    state = fx["state"]
    records, hos = _disagreeing_ledger(state)
    def crash(src, dst):
        raise OSError("power lost before the rename")
    monkeypatch.setattr(integrate.os, "replace", crash)
    cyc = integrate.Cycle(fx["repo"], fx["wt"], state, [])
    cyc.base = H("B")
    with pytest.raises(OSError):
        cyc.record({"id": "z", "head_sha": H("h-z")}, "land", "checks green", [{"id": "z"}])
    got, bad = integrate.read_ledger(state)
    assert bad == 0 and got == records and _cmp(state, hos)["passes"] is False


@pytest.mark.skipif(not _bwrap_works(), reason="bwrap is missing or cannot create a namespace on this host")
def test_a_checkout_directly_under_home_leaves_home_masked(fx, monkeypatch):
    repo, wt = fx["repo"], fx["wt"]
    (repo / ".conclave").mkdir()
    shutil.copy(ROOT / ".conclave" / "lanes.toml", repo / ".conclave" / "lanes.toml")
    monkeypatch.setattr(integrate, "lane_worktrees", REAL_LANE_WORKTREES)
    integrate.ensure_worktree(repo, wt, integrate.fetch_base(repo, wt))
    home = repo.resolve().parent                               # the checkout's parent is HOME itself
    (home / ".netrc").write_text("machine example.invalid login op password secret\n")
    argv = integrate.sandbox_argv(repo, wt, home=home, state=fx["state"])
    probe = f"cat {home / '.netrc'}; git -C {repo} rev-parse -q HEAD >/dev/null && echo ok"
    r = subprocess.run(argv + ["bash", "-c", probe], capture_output=True, text=True, timeout=60)
    assert "secret" not in r.stdout and r.stdout.strip().endswith("ok"), r.stdout + r.stderr


@pytest.mark.parametrize("left", ["the document", "the old line ledger"])
def test_a_ledger_that_goes_missing_after_its_first_record_is_not_a_new_history(fx, left):
    state = fx["state"]
    _, hos = _disagreeing_ledger(state)
    (state / integrate.LEDGER).unlink()
    if left == "the old line ledger":
        (state / integrate.STARTED).unlink()
        (state / integrate.LEGACY).write_text("{}\n")
    rec = _cmp(state, hos)
    assert rec["unreadable"] == 1 and rec["passes"] is False
    cyc = integrate.Cycle(fx["repo"], fx["wt"], state, [])
    cyc.base = H("B")
    with pytest.raises(integrate.Refused):
        cyc.record({"id": "z", "head_sha": H("h-z")}, "land", "checks green", [{"id": "z"}])


# ------------------------------------------------------------------------------- performance pass regressions

def test_a_singleton_failure_reuses_its_own_run_and_checks_only_the_base_again(fx):
    h = handoff(fx, "H", {"docs/n.md": "n\n"})
    lints = []

    def rule(wt, label):
        if label == "lint":
            lints.append(wt)
        return label == "lint" and (wt / "docs/n.md").exists()

    made = Checks(fx, rule=rule).cycle().run([h])
    assert verdicts(made)["H"] == ("fail", "check") and len(lints) == 2       # the candidate once, the base once


def test_a_clean_batch_is_picked_once(fx, monkeypatch):
    a, b = handoff(fx, "A", {"docs/a.md": "a\n"}), handoff(fx, "B", {"docs/b.md": "b\n"})
    picked = []
    real = integrate.pick
    monkeypatch.setattr(integrate, "pick", lambda wt, h, hooks: picked.append(h["id"]) or real(wt, h, hooks))
    made = Checks(fx).cycle().run([a, b])
    assert {v for v, _ in verdicts(made).values()} == {"land"} and picked == ["A", "B"]


def test_a_spent_budget_starts_no_check(fx):
    h = handoff(fx, "H", {"docs/n.md": "n\n"})
    checks = Checks(fx)
    cyc = checks.cycle()
    cyc.budget = 0
    assert verdicts(cyc.run([h]))["H"] == ("inconclusive", "the check budget ran out")
    assert checks._labels == set()


def test_a_budget_spent_in_the_final_tree_inspection_is_not_green(fx, monkeypatch):
    h = handoff(fx, "H", {"docs/n.md": "n\n"})
    cyc = Checks(fx).cycle()
    cyc.budget = 0.2
    real_plan, real_dirty = cyc.plan, integrate.tree_dirty
    cyc.plan = lambda *a: real_plan(*a)[:1]                      # one leg: only the final inspection can expire
    monkeypatch.setattr(integrate, "tree_dirty", lambda *a: time.sleep(0.3) or real_dirty(*a))
    assert verdicts(cyc.run([h]))["H"] == ("inconclusive", "the check budget ran out")


def test_a_damaged_ledger_refuses_the_cycle_before_any_check(fx):
    h = handoff(fx, "H", {"docs/n.md": "n\n"})
    fx["state"].mkdir(parents=True, exist_ok=True)
    (fx["state"] / integrate.LEDGER).write_text("{")
    checks = Checks(fx)
    with pytest.raises(integrate.Refused):
        checks.cycle().run([h])
    assert checks._labels == set()


def test_base_runs_are_shared_unless_the_check_reads_the_paths(fx):
    cyc = Checks(fx).cycle()
    cyc.base = H("B")
    calls = []
    cyc.check = lambda *a, **k: calls.append(1) or {"status": "green"}
    wide = {"argv": ["bash", "build"]}
    cyc.base_run(wide, ["a"])
    cyc.base_run(wide, ["b"])
    assert len(calls) == 1
    reads = {"argv": ["bash", "tooling", str(cyc.state / "changed-paths.txt")]}
    cyc.base_run(reads, ["a"])
    cyc.base_run(reads, ["b"])
    assert len(calls) == 3


def test_a_fifo_owner_file_is_refused_without_holding_the_bus_lock(fx):
    import signal
    owner = lanes.bus_dir() / "repo.json"
    owner.unlink()
    os.mkfifo(owner)
    class Hung(Exception):                                       # not an OSError, so no handler converts it
        pass

    def hung(*_):
        raise Hung("the owner read blocked")
    old = signal.signal(signal.SIGALRM, hung)
    signal.alarm(20)                                             # a blocked open would hang the test
    try:
        with pytest.raises(integrate.Refused):
            integrate.read_handoffs(fx["repo"])
        with lanes.bus_lock():
            pass
    finally:
        signal.alarm(0)
        signal.signal(signal.SIGALRM, old)


def test_the_real_check_wrapper_leaves_the_candidate_tree_clean(tmp_path):
    tree, out = tmp_path / "tree", tmp_path / "out"
    tree.mkdir()
    out.mkdir()
    git(tree, "init", "-q")
    env = dict(os.environ, RUN_ARTIFACT_ROOT=str(out))
    r = subprocess.run(["bash", str(ROOT / "scripts/overnight/run-artifact.sh"), "verify-lint", "--", "true"],
                       cwd=tree, env=env, capture_output=True, text=True, timeout=60)
    assert r.returncode == 0, r.stderr
    assert git(tree, "status", "--porcelain", "--ignored") == ""
    assert (out / ".claude/state/artifact-verdicts/verify-lint.json").exists()


def test_a_failing_check_keeps_its_failure_ledger_outside_the_candidate(tmp_path):
    tree, out = tmp_path / "tree", tmp_path / "out"
    tree.mkdir()
    out.mkdir()
    git(tree, "init", "-q")
    env = dict(os.environ, RUN_ARTIFACT_ROOT=str(out))
    r = subprocess.run(["bash", str(ROOT / "scripts/overnight/run-artifact.sh"), "verify-lint", "--", "false"],
                       cwd=tree, env=env, capture_output=True, text=True, timeout=60)
    assert r.returncode == 1 and json.loads(r.stdout)["exit"] == 1
    assert git(tree, "status", "--porcelain", "--ignored") == ""
    assert (out / ".claude/state/failure-ledger.jsonl").exists()


def test_a_wrapper_inside_the_check_writes_beside_its_own_tree(tmp_path):
    outer, inner, out = tmp_path / "outer", tmp_path / "inner", tmp_path / "out"
    for d in (outer, inner, out):
        d.mkdir()
    wrapper = ROOT / "scripts/overnight/run-artifact.sh"
    env = dict(os.environ, RUN_ARTIFACT_ROOT=str(out))
    nested = f"cd {inner} && bash {wrapper} nested -- true >/dev/null"
    r = subprocess.run(["bash", str(wrapper), "outer", "--", "bash", "-c", nested],
                       cwd=outer, env=env, capture_output=True, text=True, timeout=60)
    assert r.returncode == 0, r.stderr
    assert json.loads((inner / ".claude/state/last-artifact.json").read_text())["label"] == "nested"


def test_a_slow_first_assembly_spends_the_candidate_budget(fx, monkeypatch):
    h = handoff(fx, "H", {"docs/n.md": "n\n"})
    checks = Checks(fx)
    cyc = checks.cycle()
    cyc.budget = 0.2
    real = integrate.pick
    picks = []
    monkeypatch.setattr(integrate, "pick", lambda *a: picks.append(1) or time.sleep(0.3) or real(*a))
    h2 = handoff(fx, "H2", {"docs/m.md": "m\n"})
    assert set(verdicts(cyc.run([h, h2])).values()) == {("inconclusive", "the check budget ran out")}
    assert checks._labels == set() and len(picks) == 1         # expiry starts no further pick, diff or plan


def test_no_git_call_starts_past_the_candidate_clock(fx, monkeypatch):
    calls = []
    real = subprocess.Popen
    monkeypatch.setattr(integrate.subprocess, "Popen", lambda *a, **k: calls.append(a) or real(*a, **k))
    with integrate.candidate_clock(time.monotonic() - 1), pytest.raises(subprocess.TimeoutExpired):
        integrate.tree_dirty(fx["wt"], H("x"))
    assert calls == []
    with integrate.candidate_clock(time.monotonic() + 5):
        integrate.git(fx["repo"], "rev-parse", "HEAD")
    assert len(calls) == 1 and integrate._CLOCK[0] is None


def test_a_git_timeout_in_the_first_assembly_is_inconclusive_and_resets(fx, monkeypatch):
    a, b = handoff(fx, "A", {"docs/a.md": "a\n"}), handoff(fx, "B", {"docs/b.md": "b\n"})

    def slow(*_):
        raise subprocess.TimeoutExpired(["git", "cherry-pick"], 300)

    monkeypatch.setattr(integrate, "pick", slow)
    made = Checks(fx).cycle().run([a, b])
    assert verdicts(made) == {"A": ("inconclusive", "the check budget ran out"),
                              "B": ("inconclusive", "the check budget ran out")}
    assert git(fx["wt"], "status", "--porcelain") == ""


def test_a_conflict_probe_that_times_out_is_inconclusive_for_that_handoff(fx, monkeypatch):
    c = handoff(fx, "C", {"docs/x.md": "theirs\n"})
    advance_main(fx, {"docs/x.md": "ours\n"})
    real, n = integrate.pick, []

    def pick(wt, h, hooks):
        n.append(h["id"])
        if len(n) > 1:                                       # the solo probe after the batch conflict
            raise subprocess.TimeoutExpired(["git", "cherry-pick"], 300)
        return real(wt, h, hooks)

    monkeypatch.setattr(integrate, "pick", pick)
    assert verdicts(Checks(fx).cycle().run([c])) == {"C": ("inconclusive", "the check budget ran out")}


def test_a_lock_left_by_a_killed_git_call_does_not_stop_the_next_cycle(fx):
    h = handoff(fx, "H", {"docs/n.md": "n\n"})
    Checks(fx).cycle().run([])                                   # creates the integrator worktree
    gitdir = Path(git(fx["wt"], "rev-parse", "--absolute-git-dir"))
    (gitdir / "index.lock").write_text("")
    (gitdir / "HEAD.lock").write_text("")
    assert verdicts(Checks(fx).cycle().run([h]))["H"] == ("land", "checks green")


def test_the_ownership_check_reads_the_common_dir_through_the_clock(fx, monkeypatch):
    (fx["repo"] / ".conclave").mkdir()
    shutil.copy(ROOT / ".conclave" / "lanes.toml", fx["repo"] / ".conclave" / "lanes.toml")
    monkeypatch.setattr(integrate, "lane_worktrees", REAL_LANE_WORKTREES)
    monkeypatch.setattr(lanes, "_rev_path", lambda *a, **k: pytest.fail("lane_trees read git itself"))
    with integrate.candidate_clock(time.monotonic() - 1), pytest.raises(subprocess.TimeoutExpired):
        integrate.lane_worktrees(fx["repo"])
    assert fx["repo"].resolve() in [p.resolve() for p in integrate.lane_worktrees(fx["repo"])]


def test_a_range_diff_keeps_its_own_short_limit(fx, monkeypatch):
    h = handoff(fx, "H", {"docs/n.md": "n\n"})
    seen = []
    real = integrate.git
    monkeypatch.setattr(integrate, "git", lambda *a, **k: (a[1] == "diff" and a[2] == "--no-renames"
                                                            and seen.append(k.get("timeout"))) or real(*a, **k))
    Checks(fx).cycle().run([h])
    assert seen and all(t == integrate.PATHS_SECS for t in seen)


def test_a_git_timeout_ends_the_children_git_started(tmp_path):
    git(tmp_path, "init", "-q")
    pidfile = tmp_path / "child.pid"
    alias = f"alias.slow=!sh -c 'sleep 20 & echo $! > {pidfile}; wait'"
    began = time.monotonic()
    with pytest.raises(subprocess.TimeoutExpired):
        integrate.git(tmp_path, "-c", alias, "slow", timeout=1)
    assert time.monotonic() - began < 5                          # a surviving child would hold the pipes open
    pid = int(pidfile.read_text())
    deadline = time.monotonic() + 5
    while time.monotonic() < deadline:
        try:
            os.kill(pid, 0)
        except ProcessLookupError:
            break
        time.sleep(0.05)
    else:
        pytest.fail("the child git started outlived the timeout")


def test_the_common_dir_lookup_keeps_its_short_limit(fx, monkeypatch):
    seen = []
    real = integrate.git
    monkeypatch.setattr(integrate, "git", lambda *a, **k: ("--git-common-dir" in a and seen.append(k.get("timeout")))
                        or real(*a, **k))
    monkeypatch.setattr(integrate, "lane_worktrees", REAL_LANE_WORKTREES)
    (fx["repo"] / ".conclave").mkdir()
    shutil.copy(ROOT / ".conclave" / "lanes.toml", fx["repo"] / ".conclave" / "lanes.toml")
    integrate.lane_worktrees(fx["repo"])
    assert seen == [lanes.GIT_SECS]


def _slow_git_alias(tmp_path):
    git(tmp_path, "init", "-q")
    pidfile = tmp_path / "child.pid"
    return pidfile, f"alias.slow=!sh -c 'sleep 20 & echo $! > {pidfile}; wait'"


def _gone_soon(pid: int) -> bool:
    deadline = time.monotonic() + 5
    while time.monotonic() < deadline:
        try:
            os.kill(pid, 0)
        except ProcessLookupError:
            return True
        time.sleep(0.05)
    return False


def test_an_interrupted_git_call_ends_its_group_before_unwinding(tmp_path):
    import signal
    pidfile, alias = _slow_git_alias(tmp_path)

    def interrupt(*_):
        raise KeyboardInterrupt

    old = signal.signal(signal.SIGALRM, interrupt)
    signal.alarm(1)
    try:
        with pytest.raises(KeyboardInterrupt):
            integrate.git(tmp_path, "-c", alias, "slow", timeout=60)
    finally:
        signal.alarm(0)
        signal.signal(signal.SIGALRM, old)
    assert _gone_soon(int(pidfile.read_text()))


def test_a_sigterm_unwinds_and_ends_the_running_git_group(tmp_path):
    import signal
    pidfile, alias = _slow_git_alias(tmp_path)
    code = ("import sys; sys.path.insert(0, sys.argv[1]); import integrate; integrate.unwind_on_sigterm(); "
            "integrate.git(__import__('pathlib').Path(sys.argv[2]), '-c', sys.argv[3], 'slow', timeout=60)")
    proc = subprocess.Popen([sys.executable, "-c", code, str(ROOT / "scripts/overnight"), str(tmp_path), alias])
    try:
        deadline = time.monotonic() + 10
        while not pidfile.exists() and time.monotonic() < deadline:
            time.sleep(0.05)
        assert pidfile.exists()
        proc.send_signal(signal.SIGTERM)
        assert proc.wait(timeout=10) == 128 + signal.SIGTERM
    finally:
        if proc.poll() is None:
            proc.kill()
            proc.wait()
    assert _gone_soon(int(pidfile.read_text()))


# ------------------------------------------------------------------------------- completion pass regressions

def test_a_fifo_in_place_of_the_ledger_is_unreadable_and_frees_the_lock(fx):
    import signal

    class Hung(Exception):
        pass

    def hung(*_):
        raise Hung("the ledger read blocked")

    state = fx["state"]
    state.mkdir(parents=True, exist_ok=True)
    os.mkfifo(state / integrate.LEDGER)
    old = signal.signal(signal.SIGALRM, hung)
    signal.alarm(10)
    try:
        assert integrate.read_ledger(state) == ([], 1)
        with pytest.raises(integrate.Refused):
            Checks(fx).cycle().run([handoff(fx, "H", {"docs/n.md": "n\n"})])
        with integrate.single_instance(state):
            pass
    finally:
        signal.alarm(0)
        signal.signal(signal.SIGALRM, old)


def test_a_landing_reverted_on_main_fails_the_record(fx):
    state = fx["state"]
    records, hos = _disagreeing_ledger(state)
    records = records[:-1] + [_obs("h10", "land")]                 # eleven agreements as the bus stands
    integrate.write_ledger(state, records)
    assert _cmp(state, hos)["passes"] is True
    obs, bad = integrate.read_ledger(state)
    rec = integrate.compare(obs, hos, unreadable=bad, reverted={"h3"})
    assert rec["passes"] is False and [r["handoff"] for r in rec["disagreements"]] == ["h3"]
    fail = [_obs(f"h{i}", "land") for i in range(10)] + [_obs("h10", "fail", reason="check")]
    assert integrate.compare(fail, hos, reverted={"h10"})["rows"][-1]["result"] == "agree"


def _landed(pre, main_sha, *shas, head=None, base=None):
    """A landed handoff as the bus records it: the worker range base..head (by default the picks themselves,
    made straight on main from `pre`) and the picks that landed it."""
    return {"state": "landed", "pre_integration_main_sha": pre, "main_sha": main_sha, "integrated_shas": list(shas),
            "base_sha": base or pre, "head_sha": head or (shas[-1] if shas else main_sha)}


def _work(repo, pre, *changes):
    """Commits on a worker branch from `pre`, one per change (path: text, None deletes it); main is checked out
    again after. A real handoff's range holds only the worker's own commits."""
    git(repo, "checkout", "-q", "--detach", pre)
    out = [commit(repo, files, f"worker step {i}") for i, files in enumerate(changes, 1)]
    git(repo, "checkout", "-q", "main")
    return out


def _pick(repo, sha):
    git(repo, "cherry-pick", sha)
    return git(repo, "rev-parse", "HEAD")


def _publish(repo):
    git(repo, "update-ref", integrate.PUBLISHED_REF, git(repo, "rev-parse", "HEAD"))


def _outcomes(repo, hos):
    return integrate.landing_outcomes(repo, hos, hos.keys())


def test_reverts_are_read_from_the_fetched_main(fx):
    repo = fx["repo"]
    pre = git(repo, "rev-parse", "main")
    landed = commit(repo, {"docs/landed.md": "x\n"}, "integrate H")
    kept = commit(repo, {"docs/kept.md": "y\n"}, "integrate K")
    hos = {"H": _landed(pre, landed, landed), "K": _landed(landed, kept, kept)}
    _publish(repo)
    assert _outcomes(repo, hos) == (set(), {})
    git(repo, "update-ref", "-d", integrate.PUBLISHED_REF)
    assert _outcomes(repo, hos) == (set(), {"H": "no fetched main", "K": "no fetched main"})
    git(repo, "revert", "--no-edit", landed)
    _publish(repo)
    assert _outcomes(repo, hos) == ({"H"}, {})


def test_the_supervisors_batch_rollback_counts_as_a_revert(fx):
    repo = fx["repo"]
    pre = git(repo, "rev-parse", "main")
    a = commit(repo, {"docs/a.md": "a\n"}, "integrate H part 1")
    b = commit(repo, {"docs/b.md": "b\n"}, "integrate H part 2")
    hos = {"H": _landed(pre, b, a, b)}
    git(repo, "revert", "--no-commit", b, a)
    git(repo, "commit", "-q", "-m", "supervisor: roll back machinery commits " + a[:9] + " " + b[:9])
    _publish(repo)
    assert _outcomes(repo, hos) == ({"H"}, {})


def test_a_stale_cycle_base_never_hides_a_rollback_on_the_fetched_main(fx):
    repo = fx["repo"]
    pre = git(repo, "rev-parse", "main")
    landed = commit(repo, {"docs/l.md": "l\n"}, "integrate H")
    git(repo, "update-ref", integrate.BASE_REF, pre)                 # the last cycle pinned the base before it
    git(repo, "revert", "--no-edit", landed)
    _publish(repo)
    assert _outcomes(repo, {"H": _landed(pre, landed, landed)}) == ({"H"}, {})


def test_an_unreadable_or_unpublished_landing_is_undecided(fx):
    repo = fx["repo"]
    pre = git(repo, "rev-parse", "main")
    landed = commit(repo, {"docs/l.md": "l\n"}, "integrate H")
    _publish(repo)
    bogus = "1" * 40
    assert list(_outcomes(repo, {"H": _landed(pre, bogus, bogus)})[1]) == ["H"]
    later = commit(repo, {"docs/m.md": "m\n"}, "integrate J")              # not on the published tip yet
    assert list(_outcomes(repo, {"J": _landed(landed, later, later)})[1]) == ["J"]


def test_an_unreadable_pick_beside_a_readable_one_is_undecided(fx):
    repo = fx["repo"]
    pre = git(repo, "rev-parse", "main")
    landed = commit(repo, {"docs/l.md": "l\n"}, "integrate H")
    _publish(repo)
    undone, undecided = _outcomes(repo, {"H": _landed(pre, landed, landed, "2" * 40, head=landed)})
    assert not undone and list(undecided) == ["H"] and "cannot read recorded commit" in undecided["H"]
    git(repo, "revert", "--no-edit", landed)                 # the readable part is back: still no evidence
    _publish(repo)
    undone, undecided = _outcomes(repo, {"H": _landed(pre, landed, landed, "2" * 40, head=landed)})
    assert not undone and list(undecided) == ["H"] and "cannot read recorded commit" in undecided["H"]


def test_reverting_an_unrelated_commit_in_the_range_leaves_the_landing_standing(fx):
    repo = fx["repo"]
    pre = git(repo, "rev-parse", "main")
    other = commit(repo, {"docs/other.md": "o\n"}, "runner: its own section")
    mine = commit(repo, {"docs/mine.md": "m\n"}, "integrate H")
    git(repo, "revert", "--no-edit", other)
    _publish(repo)
    assert _outcomes(repo, {"H": _landed(pre, mine, mine, base=other)}) == (set(), {})


def test_abandoned_picks_of_a_rebuilt_candidate_are_not_the_landing(fx):
    repo = fx["repo"]
    pre = git(repo, "rev-parse", "main")
    git(repo, "checkout", "-q", "-b", "abandoned")
    dropped = commit(repo, {"docs/first-try.md": "first try\n"}, "integrate H (abandoned)")
    git(repo, "checkout", "-q", "main")
    landed = commit(repo, {"docs/h.md": "h\n"}, "integrate H")
    _publish(repo)
    assert _outcomes(repo, {"H": _landed(pre, landed, dropped, landed)}) == (set(), {})


def test_half_of_one_commit_undone_is_undecided(fx):
    repo = fx["repo"]
    pre = git(repo, "rev-parse", "main")
    landed = commit(repo, {"docs/a.md": "a\n", "docs/b.md": "b\n"}, "integrate H")
    git(repo, "rm", "-q", "docs/b.md")
    git(repo, "commit", "-q", "-m", "runner: drop one file")
    _publish(repo)
    undone, undecided = _outcomes(repo, {"H": _landed(pre, landed, landed)})
    assert not undone and undecided == {"H": "part of its change is undone"}


def test_dependent_picks_stand_and_roll_back_as_one_change(fx):
    repo = fx["repo"]
    pre = git(repo, "rev-parse", "main")
    first = commit(repo, {"docs/d.md": "one\n"}, "integrate H part 1")
    second = commit(repo, {"docs/d.md": "two\n"}, "integrate H part 2")
    hos = {"H": _landed(pre, second, first, second)}
    _publish(repo)
    assert _outcomes(repo, hos) == (set(), {})                  # the exact tree that landed
    git(repo, "revert", "--no-commit", second, first)
    git(repo, "commit", "-q", "-m", "supervisor: roll back")
    _publish(repo)
    assert _outcomes(repo, hos) == ({"H"}, {})


def test_a_landing_recorded_without_picks_is_read_from_the_worker(fx):
    repo = fx["repo"]
    pre = git(repo, "rev-parse", "main")
    worker = commit(repo, {"docs/w.md": "w\n"}, "worker: its section")     # merged fast-forward, no picks
    stamp = commit(repo, {"docs/stamp.md": "s\n"}, "runner: stamp")
    h = _landed(pre, stamp, head=worker)
    _publish(repo)
    assert _outcomes(repo, {"W": h}) == (set(), {})
    git(repo, "revert", "--no-edit", worker)
    _publish(repo)
    assert _outcomes(repo, {"W": h}) == ({"W"}, {})


def test_a_surviving_file_never_hides_a_rollback_in_another(fx):
    repo = fx["repo"]
    commit(repo, {"src/code.c": "a\nb\nc\nd\ne\nf\ng\n"}, "base")
    pre = git(repo, "rev-parse", "main")
    landed = commit(repo, {"src/code.c": "a\nB\nc\nd\ne\nf\ng\n", "docs/code.md": "doc\n"}, "integrate H")
    hos = {"H": _landed(pre, landed, landed)}
    commit(repo, {"src/code.c": "a\nb\nc\nd\ne\nf\nG\n"}, "runner: undo H in code, own edit kept")
    _publish(repo)
    undone, undecided = _outcomes(repo, hos)
    assert not undone and undecided == {"H": "part of its change is undone"}


def test_a_landed_file_edited_since_still_stands(fx):
    repo = fx["repo"]
    commit(repo, {"src/code.c": "a\nb\nc\nd\ne\nf\ng\n"}, "base")
    pre = git(repo, "rev-parse", "main")
    landed = commit(repo, {"src/code.c": "a\nB\nc\nd\ne\nf\ng\n", "docs/new.md": "new\n"}, "integrate H")
    commit(repo, {"src/code.c": "a\nB\nc\nd\ne\nf\nG\n", "docs/new.md": "new, edited\n"}, "runner: edits")
    _publish(repo)
    assert _outcomes(repo, {"H": _landed(pre, landed, landed)}) == (set(), {})


def test_cherry_picked_copies_of_a_handoff_without_picks_are_its_landing(fx):
    repo = fx["repo"]
    pre = git(repo, "rev-parse", "main")
    git(repo, "checkout", "-q", "-b", "worker")
    c1 = commit(repo, {"docs/c1.md": "1\n"}, "worker 1")
    c2 = commit(repo, {"docs/c2.md": "2\n"}, "worker 2")
    git(repo, "checkout", "-q", "main")
    git(repo, "merge", "-q", "--ff-only", c1)
    commit(repo, {"docs/main.md": "m\n"}, "runner: its own")
    git(repo, "cherry-pick", c2)
    h = _landed(pre, git(repo, "rev-parse", "HEAD"), head=c2)
    h["base_sha"] = pre
    _publish(repo)
    assert _outcomes(repo, {"W": h}) == (set(), {})
    git(repo, "revert", "--no-edit", "HEAD")                 # the copied commit only
    _publish(repo)
    undone, undecided = _outcomes(repo, {"W": h})
    assert not undone and undecided == {"W": "part of its change is undone"}
    git(repo, "checkout", "-q", "-b", "lost", pre)
    lost = commit(repo, {"docs/lost.md": "l\n"}, "worker 3, never landed")
    h2 = dict(h, head_sha=lost)
    git(repo, "checkout", "-q", "main")
    assert "not on its recorded landing" in _outcomes(repo, {"W": h2})[1]["W"]


def test_a_damaged_fetched_tree_leaves_landings_undecided(fx):
    repo = fx["repo"]
    pre = git(repo, "rev-parse", "main")
    landed = commit(repo, {"deep/dir/f.md": "f\n"}, "integrate H")
    _publish(repo)
    sub = git(repo, "rev-parse", f"{landed}:deep/dir")
    obj = Path(git(repo, "rev-parse", "--git-path", "objects")) / sub[:2] / sub[2:]
    if not obj.is_absolute():
        obj = repo / obj
    obj.chmod(0o644)
    obj.unlink()                                             # the commit reads, one subtree does not
    undone, undecided = _outcomes(repo, {"H": _landed(pre, landed, landed)})
    assert not undone and list(undecided) == ["H"] and "cannot read" in undecided["H"]


def test_a_damaged_tree_on_the_tip_alone_is_never_read_as_a_rollback(fx):
    repo = fx["repo"]
    pre = git(repo, "rev-parse", "main")
    landed = commit(repo, {"deep/dir/f.md": "f\n"}, "integrate H")
    commit(repo, {"deep/dir/g.md": "g\n"}, "runner: a neighbour")    # the tip's deep/dir is a new tree
    _publish(repo)
    sub = git(repo, "rev-parse", "HEAD:deep/dir")
    obj = Path(git(repo, "rev-parse", "--git-path", "objects")) / sub[:2] / sub[2:]
    if not obj.is_absolute():
        obj = repo / obj
    obj.chmod(0o644)
    obj.unlink()                                             # the landing reads; the tip's subtree does not
    undone, undecided = _outcomes(repo, {"H": _landed(pre, landed, landed)})
    assert not undone and list(undecided) == ["H"] and "cannot read" in undecided["H"]


def test_a_dropped_execute_bit_is_not_a_standing_landing(fx):
    repo = fx["repo"]
    commit(repo, {"scripts/run.sh": "echo a\n"}, "base")
    pre = git(repo, "rev-parse", "main")
    commit(repo, {"scripts/run.sh": "echo b\n"}, "integrate H")
    git(repo, "update-index", "--chmod=+x", "scripts/run.sh")
    git(repo, "commit", "-q", "--amend", "--no-edit")
    landed = git(repo, "rev-parse", "HEAD")
    git(repo, "update-index", "--chmod=-x", "scripts/run.sh")
    git(repo, "commit", "-q", "-m", "runner: drop the execute bit only")
    _publish(repo)
    undone, undecided = _outcomes(repo, {"H": _landed(pre, landed, landed)})
    assert not undone and list(undecided) == ["H"]


def test_a_reused_pathname_never_stands_for_a_reverted_addition(fx):
    repo = fx["repo"]
    pre = git(repo, "rev-parse", "main")
    landed = commit(repo, {"docs/helper.md": "helper\n"}, "integrate H")
    git(repo, "revert", "--no-edit", landed)
    commit(repo, {"docs/helper.md": "something else\n"}, "runner: an unrelated file of that name")
    _publish(repo)
    undone, undecided = _outcomes(repo, {"H": _landed(pre, landed, landed)})
    assert not undone and list(undecided) == ["H"]


def test_repeated_worker_patches_use_distinct_copies(fx):
    repo = fx["repo"]
    pre = git(repo, "rev-parse", "main")
    git(repo, "checkout", "-q", "-b", "worker")
    add = commit(repo, {"docs/again.md": "x\n"}, "worker: add")
    git(repo, "revert", "--no-edit", add)
    commit(repo, {"docs/again.md": "x\n"}, "worker: add again")
    head = git(repo, "rev-parse", "HEAD")
    git(repo, "checkout", "-q", "main")
    commit(repo, {"docs/main.md": "m\n"}, "runner: its own")
    git(repo, "cherry-pick", f"{pre}..{head}")
    h = _landed(pre, git(repo, "rev-parse", "HEAD"), head=head)
    h["base_sha"] = pre
    _publish(repo)
    assert _outcomes(repo, {"W": h}) == (set(), {})


def test_an_unreadable_historical_blob_leaves_only_its_landing_undecided(fx):
    repo = fx["repo"]
    lines = [f"line {i}\n" for i in range(1, 10)]
    commit(repo, {"docs/c2.md": "".join(lines)}, "base")
    pre = git(repo, "rev-parse", "main")
    mine = list(lines)
    mine[1] = "only in history\n"
    (c2,) = _work(repo, pre, {"docs/c2.md": "".join(mine)})
    commit(repo, {"docs/main.md": "m\n"}, "runner: its own")
    copied = _pick(repo, c2)
    h = _landed(pre, copied, copied, head=c2)
    mine[7] = "edited since\n"
    kept = commit(repo, {"docs/c2.md": "".join(mine), "docs/k.md": "k\n"}, "integrate K")
    _publish(repo)
    blob = git(repo, "rev-parse", f"{c2}:docs/c2.md")
    obj = Path(git(repo, "rev-parse", "--git-path", "objects")) / blob[:2] / blob[2:]
    if not obj.is_absolute():
        obj = repo / obj
    obj.chmod(0o644)
    obj.unlink()
    undone, undecided = _outcomes(repo, {"W": h, "K": _landed(copied, kept, kept)})
    assert not undone and list(undecided) == ["W"] and "cannot read" in undecided["W"]


def test_only_commits_touching_the_landing_s_paths_are_read_and_nothing_is_written(fx, monkeypatch):
    repo = fx["repo"]
    commit(repo, {"docs/m.md": "a\nb\nc\nd\ne\nf\ng\n"}, "base")
    pre = git(repo, "rev-parse", "main")
    picks = [commit(repo, {f"docs/p{i}.md": f"{i}\n"}, f"integrate H part {i}") for i in range(6)]
    picks.append(commit(repo, {"docs/m.md": "a\nB\nc\nd\ne\nf\ng\n"}, "integrate H edit"))
    unrelated = [commit(repo, {f"src/u{i}.c": f"{i}\n"}, f"runner: unrelated {i}") for i in range(8)]
    commit(repo, {"docs/m.md": "a\nB\nc\nd\ne\nf\nG\n"}, "runner: edits it since")
    _publish(repo)
    read = []
    real = lane_bus._commit_patch_id

    def counted(root, sha, **kw):
        read.append(sha)
        return real(root, sha, **kw)
    objects = set(Path(git(repo, "rev-parse", "--absolute-git-dir"), "objects").rglob("*"))
    monkeypatch.setattr(lane_bus, "_commit_patch_id", counted)
    assert integrate.landing_outcomes(repo, {"H": _landed(pre, picks[-1], *picks)}, ["H"]) == (set(), {})
    assert not set(read) & set(unrelated)                    # a commit off the landing's paths is never hashed
    assert set(Path(git(repo, "rev-parse", "--absolute-git-dir"), "objects").rglob("*")) == objects


def test_created_files_edited_since_stand_and_a_recreated_one_does_not(fx):
    repo = fx["repo"]
    pre = git(repo, "rev-parse", "main")
    landed = commit(repo, {f"docs/a{i}.md": f"{i}\n" for i in range(5)}, "integrate H")
    commit(repo, {f"docs/a{i}.md": f"{i} edited\n" for i in range(5)}, "runner: reformat")
    _publish(repo)
    assert integrate.landing_outcomes(repo, {"H": _landed(pre, landed, landed)}, ["H"]) == (set(), {})
    commit(repo, {"docs/a0.md": None}, "runner: deletes one")
    commit(repo, {"docs/a0.md": "another file of that name\n"}, "runner: a new file there")
    _publish(repo)
    undone, undecided = integrate.landing_outcomes(repo, {"H": _landed(pre, landed, landed)}, ["H"])
    assert not undone and list(undecided) == ["H"]


def test_generated_files_folded_into_a_pick_are_not_its_change(fx, monkeypatch):
    repo = fx["repo"]
    monkeypatch.setattr(lane_bus, "_generated_pathspec",
                        lambda root: ["--", ".", ":(exclude,literal)COUNT.md", ":(exclude,literal)README.md"])
    commit(repo, {"COUNT.md": "1\n", "README.md": "r1\n"}, "base")
    pre = git(repo, "rev-parse", "main")
    landed = commit(repo, {"src/h.py": "h\n", "COUNT.md": "2\n", "README.md": "r2\n"}, "integrate H (hook refresh)")
    hos = {"H": _landed(pre, landed, landed)}
    commit(repo, {"COUNT.md": "3\n", "README.md": "r3\n"}, "runner: hook refresh")
    _publish(repo)
    assert _outcomes(repo, hos) == (set(), {})
    git(repo, "rm", "-q", "src/h.py")
    commit(repo, {"COUNT.md": "4\n", "README.md": "r4\n"}, "supervisor: roll back H, hook refresh")
    _publish(repo)
    assert _outcomes(repo, hos) == ({"H"}, {})


def test_reverting_main_s_edit_between_two_picks_leaves_the_landing_standing(fx):
    repo = fx["repo"]
    lines = [f"line {i}\n" for i in range(1, 10)]
    commit(repo, {"src/one.c": "".join(lines)}, "base")
    pre = git(repo, "rev-parse", "main")
    w2, w8 = list(lines), list(lines)
    w2[1] = w8[1] = "worker edit 2\n"
    w8[7] = "worker edit 8\n"
    first_w, second_w = _work(repo, pre, {"src/one.c": "".join(w2)}, {"src/one.c": "".join(w8)})
    first = _pick(repo, first_w)
    lines[1] = "worker edit 2\n"
    lines[4] = "runner edit 5\n"
    middle = commit(repo, {"src/one.c": "".join(lines)}, "runner: its own edit")
    second = _pick(repo, second_w)
    git(repo, "revert", "--no-edit", middle)
    _publish(repo)
    assert _outcomes(repo, {"H": _landed(pre, second, first, second, head=second_w)}) == (set(), {})


def test_reverting_only_the_edit_of_a_created_file_is_undecided(fx):
    repo = fx["repo"]
    pre = git(repo, "rev-parse", "main")
    body = [f"line {i}\n" for i in range(1, 8)]
    first = commit(repo, {"src/new.c": "".join(body)}, "integrate H part 1: create")
    body[3] = "worker edit 4\n"
    second = commit(repo, {"src/new.c": "".join(body)}, "integrate H part 2: edit")
    git(repo, "revert", "--no-edit", second)
    _publish(repo)
    undone, undecided = _outcomes(repo, {"H": _landed(pre, second, first, second)})
    assert not undone and list(undecided) == ["H"]          # the creation stands, its edit does not


def test_a_later_pick_refining_the_same_line_composes_with_the_first(fx):
    repo = fx["repo"]
    body = [f"line {i}\n" for i in range(1, 10)]
    commit(repo, {"src/one.c": "".join(body)}, "base")
    pre = git(repo, "rev-parse", "main")
    body[1] = "B\n"
    first = commit(repo, {"src/one.c": "".join(body)}, "integrate H part 1")
    body[1] = "C\n"
    second = commit(repo, {"src/one.c": "".join(body)}, "integrate H part 2")
    body[7] = "runner edit 8\n"
    commit(repo, {"src/one.c": "".join(body)}, "runner: elsewhere in the file")
    _publish(repo)
    assert _outcomes(repo, {"H": _landed(pre, second, first, second)}) == (set(), {})


def test_a_pick_undoing_main_s_edit_is_not_dropped_by_equal_endpoints(fx):
    repo = fx["repo"]
    commit(repo, {"conf/setting": "A\n"}, "base")
    pre = git(repo, "rev-parse", "main")
    first = commit(repo, {"conf/setting": "B\n", "src/other.c": "o\n"}, "integrate H part 1")
    commit(repo, {"conf/setting": "C\n"}, "runner: changes the setting")
    second = commit(repo, {"conf/setting": "A\n"}, "integrate H part 2")
    hos = {"H": _landed(pre, second, first, second)}
    _publish(repo)
    assert _outcomes(repo, hos) == (set(), {})
    git(repo, "revert", "--no-edit", second)
    _publish(repo)
    undone, undecided = _outcomes(repo, hos)
    assert not undone and set(undecided) == {"H"}


def test_a_landing_read_that_times_out_leaves_the_others_decided(fx, monkeypatch):
    repo = fx["repo"]
    pre = git(repo, "rev-parse", "main")
    slow = commit(repo, {"src/slow.c": "s\n"}, "integrate S")
    mid = git(repo, "rev-parse", "main")
    fast = commit(repo, {"src/fast.c": "f\n"}, "integrate F")
    git(repo, "revert", "--no-edit", fast)
    _publish(repo)
    real = lane_bus.subprocess.run

    def timing_out(argv, *a, **kw):                     # the bus's read of S's worker range stalls
        if "diff" in argv and pre in argv and slow in argv:
            raise subprocess.TimeoutExpired(argv, 1)
        return real(argv, *a, **kw)
    monkeypatch.setattr(lane_bus.subprocess, "run", timing_out)
    hos = {"S": _landed(pre, slow, slow), "F": _landed(mid, fast, fast)}
    undone, undecided = integrate.landing_outcomes(repo, hos, ["S", "F"])
    assert undone == {"F"} and list(undecided) == ["S"] and "timed out" in undecided["S"]


def test_reverting_a_deletion_after_main_s_edit_is_undecided_and_the_rest_reported(fx):
    repo = fx["repo"]
    pre = git(repo, "rev-parse", "main")
    first = commit(repo, {"src/tmp.c": "worker\n"}, "integrate H part 1: add")
    commit(repo, {"src/tmp.c": "runner\n"}, "runner: edits it")
    git(repo, "rm", "-q", "src/tmp.c")
    second = commit(repo, {}, "integrate H part 2: delete")
    mid = git(repo, "rev-parse", "main")
    other = commit(repo, {"src/g.c": "g\n"}, "integrate G")
    git(repo, "revert", "--no-edit", second)
    _publish(repo)
    hos = {"H": _landed(pre, second, first, second), "G": _landed(mid, other, other)}
    undone, undecided = integrate.landing_outcomes(repo, hos, ["H", "G"])
    assert not undone and list(undecided) == ["H"]


def test_main_recreating_identical_bytes_between_picks_is_still_between_them(fx):
    repo = fx["repo"]
    pre = git(repo, "rev-parse", "main")
    first = commit(repo, {"src/a.c": "same\n", "src/other.c": "o\n"}, "integrate H part 1")
    git(repo, "rm", "-q", "src/a.c")
    commit(repo, {}, "runner: deletes it")
    commit(repo, {"src/a.c": "same\n"}, "runner: recreates it")
    git(repo, "rm", "-q", "src/a.c")
    second = commit(repo, {}, "integrate H part 2: delete")
    git(repo, "revert", "--no-edit", second)
    _publish(repo)
    undone, undecided = _outcomes(repo, {"H": _landed(pre, second, first, second)})
    assert not undone and set(undecided) == {"H"}


def test_main_s_edit_of_one_path_leaves_another_path_s_cancellation_alone(fx):
    repo = fx["repo"]
    lines = [f"line {i}\n" for i in range(1, 10)]
    commit(repo, {"src/one.c": "".join(lines)}, "base")
    pre = git(repo, "rev-parse", "main")
    base_text = "".join(lines)
    lines[1] = "worker edit 2\n"
    first = commit(repo, {"src/tmp.c": "t\n", "src/one.c": "".join(lines)}, "integrate H part 1")
    lines[4] = "runner edit 5\n"
    commit(repo, {"src/one.c": "".join(lines)}, "runner: edits the source")
    lines[7] = "worker edit 8\n"
    git(repo, "rm", "-q", "src/tmp.c")
    second = commit(repo, {"src/one.c": "".join(lines)}, "integrate H part 2")
    commit(repo, {"src/one.c": base_text}, "supervisor: restores the source")
    _publish(repo)
    assert _outcomes(repo, {"H": _landed(pre, second, first, second)}) == ({"H"}, {})


@pytest.mark.parametrize("mode", ["adapted", "ancestor+adapted", "cherry-pick+adapted"])
def test_every_adapted_mode_the_bus_writes_is_an_adapted_landing(mode):
    land = {"handoff": "A", "base": "b0", "verdict": "land", "solo": False}
    conflict = {"handoff": "B", "base": "b0", "verdict": "reject", "reason": "conflict"}
    hos = {"A": {"state": "landed", "pre_integration_main_sha": "b0", "landing_mode": mode},
           "B": {"state": "landed", "pre_integration_main_sha": "b0", "landing_mode": mode}}
    rows = {r["handoff"]: r for r in integrate.compare([land, conflict], hos)["rows"]}
    assert rows["A"]["result"] == "uncounted" and rows["B"]["result"] == "stricter"


def test_the_landing_scan_has_one_deadline(fx, monkeypatch):
    repo = fx["repo"]
    pre = git(repo, "rev-parse", "main")
    hos, mid = {}, pre
    for name in ("A", "B", "C"):
        sha = commit(repo, {f"src/{name}.c": "x\n"}, f"integrate {name}")
        hos[name], mid = _landed(mid, sha, sha), sha
    _publish(repo)
    real, started, skew, clock = integrate.git, [], [0.0], time.monotonic

    def stalling(cwd, *args, **kw):
        if args[0] == "merge-base" and integrate._CLOCK[0] is not None:
            started.append(args)
            skew[0] += integrate.LANDING_SCAN_SECS              # this read used the whole scan's time
            raise subprocess.TimeoutExpired(["git", *args], 1)
        return real(cwd, *args, **kw)
    monkeypatch.setattr(integrate, "git", stalling)
    monkeypatch.setattr(integrate.time, "monotonic", lambda: clock() + skew[0])
    undone, undecided = integrate.landing_outcomes(repo, hos, ["A", "B", "C"])
    assert not undone and len(started) == 1 and set(undecided) == {"A", "B", "C"}
    assert all("ran out" in why for why in undecided.values())


def test_a_slow_bus_read_spends_the_scan_s_time(fx, monkeypatch):
    repo = fx["repo"]
    pre = git(repo, "rev-parse", "main")
    hos, mid = {}, pre
    for name in ("A", "B"):
        sha = commit(repo, {f"src/{name}.c": "x\n"}, f"integrate {name}")
        hos[name], mid = _landed(mid, sha, sha), sha
    _publish(repo)
    real, skew, clock, started = lane_bus.subprocess.run, [0.0], time.monotonic, []

    def slow(argv, *a, **kw):
        started.append(argv)
        if "ls-tree" in argv and not skew[0]:
            skew[0] += integrate.LANDING_SCAN_SECS              # one bus read used the whole scan's time
        return real(argv, *a, **kw)
    monkeypatch.setattr(lane_bus.subprocess, "run", slow)
    monkeypatch.setattr(integrate.time, "monotonic", lambda: clock() + skew[0])
    monkeypatch.setattr(lane_bus.time, "monotonic", lambda: clock() + skew[0])
    undone, undecided = integrate.landing_outcomes(repo, hos, ["A", "B"])
    assert not undone and set(undecided) == {"A", "B"} and all("ran out" in w for w in undecided.values())
    late = started[[i for i, a in enumerate(started) if "ls-tree" in a][0] + 1:]
    assert not late                                           # no bus read starts after the deadline


def test_the_bus_starts_no_git_after_the_report_s_deadline(fx, monkeypatch):
    repo = fx["repo"]
    sha = commit(repo, {"src/a.c": "a\n"}, "integrate A")
    calls = []
    real_run = lane_bus.subprocess.run

    def run(argv, *a, **kw):
        calls.append(argv)
        return real_run(argv, *a, **kw)
    monkeypatch.setattr(lane_bus.subprocess, "run", run)
    with integrate.candidate_clock(time.monotonic() - 1):
        with pytest.raises(subprocess.TimeoutExpired):
            lane_bus._commit_patch_id(repo, sha)
        with pytest.raises(subprocess.TimeoutExpired):
            lane_bus._git_tree_entry(repo, sha, "src/a.c")
    assert not calls
    assert lane_bus._commit_patch_id(repo, sha) and calls               # no clock: it runs


def test_the_report_s_tip_read_starts_the_scan_clock(fx, monkeypatch):
    seen = {}

    def outcomes(repo, handoffs, ids, tip=None, deadline=None):
        seen.update(tip=tip, deadline=deadline)
        return set(), {}
    monkeypatch.setattr(integrate, "landing_outcomes", outcomes)
    real, skew, clock = integrate.git, [0.0], time.monotonic

    def slow(cwd, *args, **kw):
        if args[0] == "rev-parse" and integrate.PUBLISHED_REF in args[-1]:
            skew[0] += 290                                       # a slow tip read that still succeeds
        return real(cwd, *args, **kw)
    monkeypatch.setattr(integrate, "git", slow)
    monkeypatch.setattr(integrate.time, "monotonic", lambda: clock() + skew[0])
    integrate._compare(fx["state"], fx["repo"])
    assert seen["deadline"] - integrate.time.monotonic() <= integrate.LANDING_SCAN_SECS - 290 + 5

    def stalled(cwd, *args, **kw):
        if args[0] == "rev-parse" and integrate.PUBLISHED_REF in args[-1]:
            raise subprocess.TimeoutExpired(["git", *args], 1)
        return real(cwd, *args, **kw)
    monkeypatch.setattr(integrate, "git", stalled)
    integrate._compare(fx["state"], fx["repo"])
    assert seen["tip"] == integrate.TIP_TIMED_OUT
    repo = fx["repo"]
    pre = git(repo, "rev-parse", "main")
    sha = commit(repo, {"src/a.c": "a\n"}, "integrate A")
    monkeypatch.undo()
    assert integrate.landing_outcomes(repo, {"A": _landed(pre, sha, sha)}, ["A"], tip=integrate.TIP_TIMED_OUT) \
        == (set(), {"A": integrate.TIP_TIMED_OUT})


def test_main_s_change_after_a_path_s_last_pick_is_not_between_its_picks(fx):
    repo = fx["repo"]
    lines = [f"line {i}\n" for i in range(1, 10)]
    commit(repo, {"src/one.c": "".join(lines)}, "base")
    pre = git(repo, "rev-parse", "main")
    base_text = "".join(lines)
    lines[3] = "worker edit 4\n"
    steps = _work(repo, pre, {"src/tmp.c": "t\n"}, {"src/tmp.c": None}, {"src/one.c": "".join(lines)})
    first, second = _pick(repo, steps[0]), _pick(repo, steps[1])
    commit(repo, {"src/tmp.c": "runner's own\n"}, "runner: its own file at that path")
    third = _pick(repo, steps[2])
    commit(repo, {"src/one.c": base_text}, "supervisor: restores the source")
    _publish(repo)
    assert _outcomes(repo, {"H": _landed(pre, third, first, second, third, head=steps[2])}) == ({"H"}, {})


def test_a_fetch_during_the_report_never_moves_the_snapshot_it_reads(fx):
    repo = fx["repo"]
    pre = git(repo, "rev-parse", "main")
    landed = commit(repo, {"docs/l.md": "l\n"}, "integrate H")
    _publish(repo)
    snapshot = integrate.published_tip(repo)
    git(repo, "revert", "--no-edit", landed)
    _publish(repo)                                          # a fetch lands a rollback while the report runs
    h = _landed(pre, landed, landed)
    assert integrate.landing_outcomes(repo, {"H": h}, ["H"], tip=snapshot) == (set(), {})
    assert integrate.landing_outcomes(repo, {"H": h}, ["H"]) == ({"H"}, {})       # a fresh read sees it


def test_an_adapted_landing_stands_only_as_it_was_confirmed(fx):
    repo = fx["repo"]
    lines = [f"line {i}\n" for i in range(1, 10)]
    commit(repo, {"src/one.c": "".join(lines)}, "base")
    pre = git(repo, "rev-parse", "main")
    worker = list(lines)
    worker[1] = "worker edit 2\n"
    (w,) = _work(repo, pre, {"src/one.c": "".join(worker)})
    resolved = list(worker)
    resolved[2] = "resolved by hand\n"
    landed = commit(repo, {"src/one.c": "".join(resolved)}, "integrate H (adapted)")
    h = dict(_landed(pre, landed, landed, head=w), landing_mode="cherry-pick+adapted")
    _publish(repo)
    assert _outcomes(repo, {"H": h}) == (set(), {})
    later = list(resolved)
    later[1] = "line 2\n"                                  # the worker's edit removed, the hand resolution kept
    commit(repo, {"src/one.c": "".join(later)}, "runner: drops the worker's line")
    _publish(repo)
    undone, undecided = _outcomes(repo, {"H": h})
    assert not undone and list(undecided) == ["H"]
    commit(repo, {"src/one.c": "".join(lines)}, "supervisor: restores the source")
    _publish(repo)
    assert _outcomes(repo, {"H": h}) == ({"H"}, {})


def test_a_bundled_rollback_of_an_edit_to_a_created_file_does_not_stand(fx):
    repo = fx["repo"]
    pre = git(repo, "rev-parse", "main")
    made = "".join(f"line {i}\n" for i in range(1, 10))
    edited = made.replace("line 5\n", "worker edit 5\n")
    steps = _work(repo, pre, {"docs/new.md": made}, {"docs/new.md": edited})
    first, second = _pick(repo, steps[0]), _pick(repo, steps[1])
    commit(repo, {"docs/new.md": made.replace("line 1\n", "main edit 1\n"), "docs/other.md": "o\n"},
           "runner: drops the worker's edit beside its own")
    _publish(repo)
    undone, undecided = _outcomes(repo, {"H": _landed(pre, second, first, second, head=steps[1])})
    assert not undone and list(undecided) == ["H"]


def test_an_adapted_landing_relocated_by_hand_is_not_undone_by_a_disjoint_edit(fx):
    repo = fx["repo"]
    lines = [f"line {i}\n" for i in range(1, 10)]
    commit(repo, {"src/one.c": "".join(lines)}, "base")
    pre = git(repo, "rev-parse", "main")
    worker = list(lines)
    worker[1] = "the change\n"
    (w,) = _work(repo, pre, {"src/one.c": "".join(worker)})
    resolved = list(lines)
    resolved[6] = "the change\n"                           # the hand resolution put it elsewhere
    landed = commit(repo, {"src/one.c": "".join(resolved)}, "integrate H (adapted)")
    resolved[8] = "runner edit 9\n"
    commit(repo, {"src/one.c": "".join(resolved)}, "runner: a disjoint edit")
    _publish(repo)
    h = dict(_landed(pre, landed, landed, head=w), landing_mode="cherry-pick+adapted")
    undone, undecided = _outcomes(repo, {"H": h})
    assert not undone and list(undecided) == ["H"]


def test_a_mixed_commit_with_an_unreadable_blob_elsewhere_leaves_an_earlier_landing_standing(fx):
    repo = fx["repo"]
    commit(repo, {"docs/m.md": "a\nb\nc\nd\ne\nf\n", "docs/x.md": "x1\n"}, "base")
    pre = git(repo, "rev-parse", "main")
    landed = commit(repo, {"docs/m.md": "a\nB\nc\nd\ne\nf\n"}, "integrate H")
    commit(repo, {"docs/m.md": "a\nB\nc\nd\ne\nF\n", "docs/x.md": "x2\n"}, "runner: edits both")
    commit(repo, {"docs/x.md": "x3\n"}, "runner: x again")
    _publish(repo)
    blob = git(repo, "rev-parse", "HEAD~1:docs/x.md")
    obj = Path(git(repo, "rev-parse", "--git-path", "objects")) / blob[:2] / blob[2:]
    if not obj.is_absolute():
        obj = repo / obj
    obj.chmod(0o644)
    obj.unlink()
    assert _outcomes(repo, {"H": _landed(pre, landed, landed)}) == (set(), {})


def test_a_mode_only_change_is_undone_when_the_mode_is_back(fx):
    repo = fx["repo"]
    commit(repo, {"scripts/run.sh": "echo a\n"}, "base")
    pre = git(repo, "rev-parse", "main")
    (repo / "scripts/run.sh").chmod(0o755)
    git(repo, "add", "scripts/run.sh")
    git(repo, "commit", "-qm", "integrate H: executable")
    landed = git(repo, "rev-parse", "HEAD")
    commit(repo, {"scripts/run.sh": "echo b\n"}, "runner: its own text")       # the bit stays on disk
    (repo / "scripts/run.sh").chmod(0o644)
    git(repo, "add", "scripts/run.sh")
    git(repo, "commit", "-qm", "supervisor: drops the bit")
    _publish(repo)
    assert _outcomes(repo, {"H": _landed(pre, landed, landed)}) == ({"H"}, {})


def test_a_created_symlink_redirected_since_does_not_stand(fx):
    repo = fx["repo"]
    pre = git(repo, "rev-parse", "main")
    (repo / "docs").mkdir(exist_ok=True)
    (repo / "docs/link").symlink_to("target-a")
    git(repo, "add", "docs/link")
    git(repo, "commit", "-qm", "integrate H: a link")
    landed = git(repo, "rev-parse", "HEAD")
    (repo / "docs/link").unlink()
    (repo / "docs/link").symlink_to("target-b")
    git(repo, "add", "docs/link")
    git(repo, "commit", "-qm", "runner: points it elsewhere")
    _publish(repo)
    undone, undecided = _outcomes(repo, {"H": _landed(pre, landed, landed)})
    assert not undone and list(undecided) == ["H"]


def test_a_recorded_add_delete_and_re_add_stands(fx):
    repo = fx["repo"]
    pre = git(repo, "rev-parse", "main")
    steps = _work(repo, pre, {"docs/f.md": "f\n"}, {"docs/f.md": None}, {"docs/f.md": "f\n"})
    picks = [_pick(repo, c) for c in steps]
    _publish(repo)
    assert _outcomes(repo, {"H": _landed(pre, picks[-1], *picks, head=steps[2])}) == (set(), {})


def test_alignment_is_bounded_in_size_and_by_the_deadline():
    big = [f"{i}\n" for i in range(30000)]
    edited = big[:100] + ["changed\n"] + big[101:]
    assert lane_bus._line_opcodes(big, edited) == [                 # only the changed line is aligned
        ("equal", 0, 100, 0, 100), ("replace", 100, 101, 100, 101), ("equal", 101, 30000, 101, 30000)]
    over_budget_a = ["}\n"] * (lane_bus.ALIGN_MAX_EDITS + 10) + ["a\n"]
    over_budget_b = ["b\n"] + ["{\n"] * 5
    with pytest.raises(lane_bus.AlignBudgetError):                   # bounded for callers without a deadline too
        lane_bus._line_opcodes(over_budget_a, over_budget_b)
    with lane_bus.git_deadline(time.monotonic() + 600):
        with pytest.raises(lane_bus.ReadError):
            lane_bus._line_opcodes(over_budget_a, over_budget_b)

    class Watched(list):
        reads = 0

        def __getitem__(self, i):
            Watched.reads += 1
            return super().__getitem__(i)
    with lane_bus.git_deadline(time.monotonic() - 1):
        with pytest.raises(subprocess.TimeoutExpired):              # past the deadline not one line is read
            lane_bus._line_opcodes(Watched(["x\n"] * 1000), Watched(["x\n"] * 1000))
    assert Watched.reads == 0
    wide = ["}\n" if i % 2 == 0 else "{\n" for i in range(20002)]   # two edits 20,000 lines apart, repetitive middle
    apart = ["first\n"] + wide[1:-1] + ["last\n"]
    expected_wide = [("replace", 0, 1, 0, 1), ("equal", 1, 20001, 1, 20001), ("replace", 20001, 20002, 20001, 20002)]
    assert lane_bus._line_opcodes(wide, apart) == expected_wide
    with lane_bus.git_deadline(time.monotonic() + 600):
        assert lane_bus._line_opcodes(wide, apart) == expected_wide
    assert lane_bus._line_opcodes(["a\n"], ["b\n"]) == [("replace", 0, 1, 0, 1)]


def test_a_failing_re_merge_leaves_the_other_rows_decided(fx, monkeypatch):
    repo = fx["repo"]
    lines = [f"line {i}\n" for i in range(1, 10)]
    commit(repo, {"src/one.c": "".join(lines)}, "base")
    pre = git(repo, "rev-parse", "main")
    lines[1] = "worker edit 2\n"
    a = commit(repo, {"src/one.c": "".join(lines)}, "integrate A")
    b = commit(repo, {"docs/b.md": "b\n"}, "integrate B")
    lines[7] = "runner edit 8\n"
    commit(repo, {"src/one.c": "".join(lines)}, "runner: edits A's file since")
    _publish(repo)

    def full_disk(*args, **kwargs):
        raise OSError(28, "No space left on device")
    monkeypatch.setattr(lane_bus, "_reapply_worker_change", full_disk)
    undone, undecided = _outcomes(repo, {"A": _landed(pre, a, a), "B": _landed(a, b, b)})
    assert not undone and list(undecided) == ["A"] and "OSError" in undecided["A"]


def test_a_one_line_revert_and_reapply_in_a_large_file_stands(fx):
    repo = fx["repo"]
    lines = [f"line {i}\n" for i in range(25000)]
    commit(repo, {"src/big.c": "".join(lines)}, "base")
    pre = git(repo, "rev-parse", "main")
    lines[12000] = "worker edit\n"
    landed = commit(repo, {"src/big.c": "".join(lines)}, "integrate H")
    git(repo, "revert", "--no-edit", landed)
    git(repo, "revert", "--no-edit", "HEAD")                 # reapplied exactly
    _publish(repo)
    assert _outcomes(repo, {"H": _landed(pre, landed, landed)}) == (set(), {})


def test_a_wide_landing_reads_each_revision_once_and_each_commit_s_paths_once(fx, monkeypatch):
    repo = fx["repo"]
    pre = git(repo, "rev-parse", "main")
    steps = _work(repo, pre, *[{f"docs/f{i}.md": f"{i}\n" for i in range(k * 20, k * 20 + 20)} for k in range(3)])
    picks = [_pick(repo, c) for c in steps]
    for k in range(6):                                       # main edits the created files again and again
        commit(repo, {f"docs/f{i}.md": f"{i} edit {k}\n" for i in range(60)}, f"runner: reformat {k}")
    _publish(repo)
    calls = []
    real = lane_bus.subprocess.run

    def counted(argv, *a, **kw):
        calls.append(argv)
        return real(argv, *a, **kw)
    monkeypatch.setattr(lane_bus.subprocess, "run", counted)
    assert _outcomes(repo, {"H": _landed(pre, picks[-1], *picks, head=steps[-1])}) == (set(), {})
    ls_tree = [a for a in calls if "ls-tree" in a]
    paths_reads = [a for a in calls if "diff-tree" in a and "--stdin" not in a]
    logs = [a for a in calls if "log" in a]
    assert len(ls_tree) <= 12, len(ls_tree)                  # one per revision, not one per path
    assert len(paths_reads) <= 12, len(paths_reads)          # one per distinct commit, not one per pair
    assert len(logs) <= 2, len(logs)
    assert sum("diff" in a and "--name-only" in a and "-z" in a and steps[-1] in a for a in calls) == 1


def test_a_created_file_deleted_in_a_bundle_and_recreated_identically_does_not_stand(fx):
    repo = fx["repo"]
    pre = git(repo, "rev-parse", "main")
    landed = commit(repo, {"docs/new.md": "n\n"}, "integrate H")
    commit(repo, {"docs/new.md": None, "docs/other.md": "o\n"}, "runner: deletes it beside its own")
    commit(repo, {"docs/new.md": "n\n"}, "runner: a file of that name again")
    _publish(repo)
    undone, undecided = _outcomes(repo, {"H": _landed(pre, landed, landed)})
    assert not undone and list(undecided) == ["H"]


def test_an_adapted_landing_split_across_files_is_not_undone_by_restoring_one(fx):
    repo = fx["repo"]
    commit(repo, {"src/a.c": "a1\na2\na3\n", "src/b.c": "b1\nb2\nb3\n"}, "base")
    pre = git(repo, "rev-parse", "main")
    (w,) = _work(repo, pre, {"src/a.c": "a1\nWORK\na3\n"})
    landed = commit(repo, {"src/a.c": "a1\nWORK\na3\n", "src/b.c": "b1\nSPLIT\nb3\n"}, "integrate H (adapted)")
    commit(repo, {"src/a.c": "a1\na2\na3\n"}, "runner: restores a.c only")
    _publish(repo)
    h = dict(_landed(pre, landed, landed, head=w), landing_mode="cherry-pick+adapted")
    undone, undecided = _outcomes(repo, {"H": h})
    assert not undone and list(undecided) == ["H"]
    commit(repo, {"src/b.c": "b1\nb2\nb3\n"}, "runner: and b.c")
    _publish(repo)
    assert _outcomes(repo, {"H": h}) == ({"H"}, {})


def test_a_bundled_rollback_of_an_edit_to_a_created_file_with_a_newline_in_its_name_does_not_stand(fx):
    repo = fx["repo"]
    pre = git(repo, "rev-parse", "main")
    name = "docs/odd\nname.md"
    made = "".join(f"line {i}\n" for i in range(1, 10))
    steps = _work(repo, pre, {name: made}, {name: made.replace("line 5\n", "worker edit 5\n")})
    first, second = _pick(repo, steps[0]), _pick(repo, steps[1])
    commit(repo, {name: made.replace("line 1\n", "main edit 1\n"), "docs/other.md": "o\n"},
           "runner: drops the worker's edit beside its own")
    _publish(repo)
    undone, undecided = _outcomes(repo, {"H": _landed(pre, second, first, second, head=steps[1])})
    assert not undone and list(undecided) == ["H"]


def test_a_kept_edit_to_a_created_file_with_a_newline_in_its_name_stands(fx):
    repo = fx["repo"]
    pre = git(repo, "rev-parse", "main")
    name = "docs/odd\nname.md"
    made = "".join(f"line {i}\n" for i in range(1, 10))
    edited = made.replace("line 5\n", "worker edit 5\n")
    steps = _work(repo, pre, {name: made}, {name: edited})
    first, second = _pick(repo, steps[0]), _pick(repo, steps[1])
    commit(repo, {name: edited.replace("line 1\n", "main edit 1\n")}, "runner: its own edit, the worker's kept")
    _publish(repo)
    assert _outcomes(repo, {"H": _landed(pre, second, first, second, head=steps[1])}) == (set(), {})


def test_a_rolled_back_wide_adapted_landing_reads_each_revision_once(fx, monkeypatch):
    repo = fx["repo"]
    commit(repo, {f"src/f{i}.c": f"{i}\n" for i in range(80)}, "base")
    pre = git(repo, "rev-parse", "main")
    (w,) = _work(repo, pre, {"src/f0.c": "worker\n"})
    landed = commit(repo, {"src/f0.c": "worker\n", **{f"src/f{i}.c": f"{i} resolved\n" for i in range(1, 80)}},
                    "integrate H (adapted)")
    git(repo, "revert", "--no-edit", landed)
    _publish(repo)
    calls = []
    real = lane_bus.subprocess.run

    def counted(argv, *a, **kw):
        calls.append(argv)
        return real(argv, *a, **kw)
    monkeypatch.setattr(lane_bus.subprocess, "run", counted)
    h = dict(_landed(pre, landed, landed, head=w), landing_mode="cherry-pick+adapted")
    assert _outcomes(repo, {"H": h}) == ({"H"}, {})
    assert sum("ls-tree" in a for a in calls) <= 12              # per revision, not per path


def test_created_files_main_left_as_the_worker_made_them_are_never_re_merged(fx, monkeypatch):
    repo = fx["repo"]
    pre = git(repo, "rev-parse", "main")
    steps = _work(repo, pre, {f"docs/f{i}.md": f"{i}\n" for i in range(30)},
                  {f"docs/f{i}.md": f"{i} edited\n" for i in range(30)})
    picks = [_pick(repo, c) for c in steps]
    commit(repo, {"docs/unrelated.md": "u\n"}, "runner: something else")
    _publish(repo)
    merges = []
    real = lane_bus._reapply_worker_change
    monkeypatch.setattr(lane_bus, "_reapply_worker_change", lambda *a: merges.append(a) or real(*a))
    calls = []
    real_run = lane_bus.subprocess.run

    def counted(argv, *a, **kw):
        calls.append(argv)
        return real_run(argv, *a, **kw)
    monkeypatch.setattr(lane_bus.subprocess, "run", counted)
    assert _outcomes(repo, {"H": _landed(pre, picks[-1], *picks, head=steps[-1])}) == (set(), {})
    assert not merges and not any("--diff-filter=A" in a for a in calls)
    assert not any("cat-file" in a and "blob" in a for a in calls)              # one existence check, no reads
    assert sum("--batch" in a for a in calls) == 1


def test_restoring_only_the_hand_resolved_file_of_an_adapted_landing_does_not_stand(fx):
    repo = fx["repo"]
    commit(repo, {"src/a.c": "a1\na2\na3\n", "src/b.c": "b1\nb2\nb3\n"}, "base")
    pre = git(repo, "rev-parse", "main")
    (w,) = _work(repo, pre, {"src/a.c": "a1\nWORK\na3\n"})
    landed = commit(repo, {"src/a.c": "a1\nWORK\na3\n", "src/b.c": "b1\nSPLIT\nb3\n"}, "integrate H (adapted)")
    commit(repo, {"src/b.c": "b1\nb2\nb3\n"}, "runner: restores b.c only")
    _publish(repo)
    h = dict(_landed(pre, landed, landed, head=w), landing_mode="cherry-pick+adapted", landing_commits=[landed])
    undone, undecided = _outcomes(repo, {"H": h})
    assert not undone and list(undecided) == ["H"]


def test_an_adapted_landing_rolled_back_beside_a_batch_neighbour_is_undone(fx):
    repo = fx["repo"]
    commit(repo, {"src/a.c": "a1\na2\na3\n", "src/b.c": "b1\nb2\nb3\n"}, "base")
    pre = git(repo, "rev-parse", "main")
    (w,) = _work(repo, pre, {"src/a.c": "a1\nWORK\na3\n"})
    a = commit(repo, {"src/a.c": "a1\nWORK\na3\n", "src/b.c": "b1\nSPLIT\nb3\n"}, "integrate A (adapted)")
    b = commit(repo, {"docs/other.md": "o\n"}, "integrate B")
    commit(repo, {"src/a.c": "a1\na2\na3\n", "src/b.c": "b1\nb2\nb3\n"}, "supervisor: rolls back A")
    _publish(repo)
    ha = dict(_landed(pre, b, a, head=w), landing_mode="cherry-pick+adapted", landing_commits=[a])
    hb = dict(_landed(pre, b, b, base=a), landing_commits=[b])
    assert _outcomes(repo, {"A": ha, "B": hb}) == ({"A"}, {})


def test_a_missing_blob_both_trees_still_name_is_undecided(fx):
    repo = fx["repo"]
    pre = git(repo, "rev-parse", "main")
    landed = commit(repo, {"docs/l.md": "landed bytes\n"}, "integrate H")
    kept = commit(repo, {"docs/k.md": "k\n"}, "integrate K")
    _publish(repo)
    blob = git(repo, "rev-parse", f"{landed}:docs/l.md")
    obj = Path(git(repo, "rev-parse", "--git-path", "objects")) / blob[:2] / blob[2:]
    if not obj.is_absolute():
        obj = repo / obj
    obj.chmod(0o644)
    obj.unlink()
    undone, undecided = _outcomes(repo, {"H": _landed(pre, landed, landed), "K": _landed(landed, kept, kept)})
    assert not undone and list(undecided) == ["H"] and "cannot read" in undecided["H"]


def _object_file(repo, oid):
    obj = Path(git(repo, "rev-parse", "--git-path", "objects")) / oid[:2] / oid[2:]
    return obj if obj.is_absolute() else repo / obj


def test_a_missing_hand_resolved_blob_is_undecided_at_the_landing_and_after(fx):
    repo = fx["repo"]
    commit(repo, {"src/a.c": "a1\na2\na3\n", "src/b.c": "b1\nb2\nb3\n"}, "base")
    pre = git(repo, "rev-parse", "main")
    (w,) = _work(repo, pre, {"src/a.c": "a1\nWORK\na3\n"})
    landed = commit(repo, {"src/a.c": "a1\nWORK\na3\n", "src/b.c": "b1\nSPLIT\nb3\n"}, "integrate H (adapted)")
    kept = commit(repo, {"docs/k.md": "k\n"}, "integrate K")
    h = dict(_landed(pre, landed, landed, head=w), landing_mode="cherry-pick+adapted", landing_commits=[landed])
    k = _landed(landed, kept, kept)
    obj = _object_file(repo, git(repo, "rev-parse", f"{landed}:src/b.c"))
    obj.chmod(0o644)
    obj.unlink()
    for tip in (landed, kept):                               # at the landing itself, and at a later tip
        undone, undecided = integrate.landing_outcomes(repo, {"H": h, "K": k}, ["H", "K"], tip=tip)
        assert not undone and "H" in undecided and "cannot read" in undecided["H"]
    _publish(repo)
    assert _outcomes(repo, {"K": k}) == (set(), {})


def test_a_blob_with_a_damaged_payload_is_undecided(fx):
    repo = fx["repo"]
    pre = git(repo, "rev-parse", "main")
    landed = commit(repo, {"docs/l.md": "x" * 5000 + "\n"}, "integrate H")
    kept = commit(repo, {"docs/k.md": "k\n"}, "integrate K")
    _publish(repo)
    obj = _object_file(repo, git(repo, "rev-parse", f"{landed}:docs/l.md"))
    data = bytearray(zlib.compress(zlib.decompress(obj.read_bytes())))
    data[-6] ^= 0xFF                                         # the header still reads; the bytes do not
    obj.chmod(0o644)
    obj.write_bytes(bytes(data))
    assert subprocess.run(["git", "-C", str(repo), "cat-file", "-s", git(repo, "rev-parse", f"{landed}:docs/l.md")],
                          capture_output=True, timeout=60).returncode == 0
    undone, undecided = _outcomes(repo, {"H": _landed(pre, landed, landed), "K": _landed(landed, kept, kept)})
    assert not undone and list(undecided) == ["H"] and "cannot read" in undecided["H"]


def test_a_same_file_batch_neighbour_does_not_hide_a_mode_rollback(fx):
    repo = fx["repo"]
    commit(repo, {"scripts/x.sh": "echo a\n"}, "base")
    pre = git(repo, "rev-parse", "main")
    git(repo, "checkout", "-q", "--detach", pre)
    (repo / "scripts/x.sh").chmod(0o755)
    git(repo, "add", "scripts/x.sh")
    git(repo, "commit", "-qm", "worker: executable")
    w = git(repo, "rev-parse", "HEAD")
    git(repo, "checkout", "-q", "main")
    a = _pick(repo, w)
    b = commit(repo, {"scripts/x.sh": "echo b\n"}, "integrate B")      # the bit stays on disk
    (repo / "scripts/x.sh").chmod(0o644)
    git(repo, "add", "scripts/x.sh")
    git(repo, "commit", "-qm", "supervisor: rolls back A's bit")
    _publish(repo)
    ha = dict(_landed(pre, b, a, head=w), landing_mode="cherry-pick+adapted", landing_commits=[a])
    hb = dict(_landed(a, b, b), landing_commits=[b])
    assert _outcomes(repo, {"A": ha, "B": hb}) == ({"A"}, {})


def test_an_undecided_landing_is_its_own_unresolved_row(fx):
    records = [_obs(f"h{i}", "land") for i in range(10)]
    hos = {}
    for i in range(10):
        hos.update(_ho(f"h{i}", "landed"))
    rec = integrate.compare(records, hos, undecided={"h3": "part of its change is undone"})
    assert rec["passes"] is False and rec["unreadable"] == 0
    assert [(r["handoff"], r["result"]) for r in rec["disagreements"]] == [("h3", "unresolved")]
    assert "part of its change is undone" in rec["disagreements"][0]["why"]


def test_only_observed_handoffs_are_read_from_main(fx, monkeypatch):
    state = fx["state"]
    state.mkdir(parents=True, exist_ok=True)
    hos = {"old": {"state": "landed", "main_sha": "3" * 40}}               # landed long before the trial
    for i in range(10):
        hos.update(_ho(f"h{i}", "landed"))
    integrate.write_ledger(state, [_obs(f"h{i}", "land") for i in range(10)])
    asked = []

    def outcomes(repo, handoffs, ids, tip=None, deadline=None):
        asked.append(set(ids))
        return set(), {}

    monkeypatch.setattr(integrate, "read_handoffs", lambda repo: hos)
    monkeypatch.setattr(integrate, "landing_outcomes", outcomes)
    rec = integrate._compare(state, fx["repo"])
    assert asked == [{f"h{i}" for i in range(10)}] and rec["passes"] is True


def test_the_cli_cycle_reads_the_bus_and_leaves_it_and_the_remote_alone(fx, monkeypatch, capsys):
    c = handoff(fx, "C", {"docs/x.md": "theirs\n"})
    f = handoff(fx, "F", {"scripts/BROKEN": "x\n"})
    ok = handoff(fx, "L", {"docs/new.md": "new\n"})
    done = dict(handoff(fx, "D", {"docs/d.md": "d\n"}), state="landed")
    advance_main(fx, {"docs/x.md": "ours\n"})
    bus = lanes.bus_dir()
    recs = {h["id"]: {k: v for k, v in h.items() if k != "id"} for h in (c, f, ok, done)}
    (bus / "handoffs.json").write_text(json.dumps({"version": 1, "handoffs": recs}))
    lanes_state = lambda: {p.name: p.read_bytes() for p in bus.iterdir() if p.is_file() and p.name != "bus.lock"}
    before = lanes_state()
    tip = git(fx["origin"], "rev-parse", "main")
    checks = Checks(fx, rule=lambda wt, label: (wt / "scripts" / "BROKEN").exists())
    real = integrate.Cycle
    monkeypatch.setattr(integrate, "Cycle", lambda repo, wt, state, sandbox: real(repo, wt, state, [], runner=checks))
    monkeypatch.chdir(fx["repo"])
    assert integrate.main(["cycle", "--worktree", str(fx["wt"])]) == 0
    made = json.loads(capsys.readouterr().out)["observations"]
    assert verdicts(made) == {"C": ("reject", "conflict"), "F": ("fail", "check"), "L": ("land", "checks green")}
    assert lanes_state() == before                               # bus.lock is the bus's own reader lock
    assert git(fx["origin"], "rev-parse", "main") == tip


@pytest.mark.parametrize("signame", ["SIGTERM", "SIGINT"])
def test_a_stop_while_git_starts_still_ends_its_group(tmp_path, monkeypatch, signame):
    import signal
    signum = getattr(signal, signame)
    pidfile, alias = _slow_git_alias(tmp_path)
    real = subprocess.Popen

    class StoppedWhileStarting(real):
        def __init__(self, *a, **kw):
            super().__init__(*a, **kw)
            deadline = time.monotonic() + 10
            while not pidfile.exists() and time.monotonic() < deadline:
                time.sleep(0.05)
            os.kill(os.getpid(), signum)             # after the fork, before the caller holds the process

    old = signal.getsignal(signal.SIGTERM), signal.getsignal(signal.SIGINT)
    integrate.unwind_on_sigterm()
    signal.signal(signal.SIGINT, signal.default_int_handler)
    monkeypatch.setattr(subprocess, "Popen", StoppedWhileStarting)
    try:
        with pytest.raises((SystemExit, KeyboardInterrupt)):
            integrate.git(tmp_path, "-c", alias, "slow", timeout=60)
    finally:
        signal.signal(signal.SIGTERM, old[0])
        signal.signal(signal.SIGINT, old[1])
    assert pidfile.exists() and _gone_soon(int(pidfile.read_text()))
    assert signal.pthread_sigmask(signal.SIG_BLOCK, set()) == set()      # the caller's mask is restored


def test_a_second_stop_during_cleanup_still_ends_the_group(tmp_path, monkeypatch):
    import signal
    pidfile, alias = _slow_git_alias(tmp_path)
    real_popen, real_group_end = subprocess.Popen, os.killpg

    class StoppedOnceRunning(real_popen):
        def __init__(self, *a, **kw):
            super().__init__(*a, **kw)
            deadline = time.monotonic() + 10
            while not pidfile.exists() and time.monotonic() < deadline:
                time.sleep(0.05)
            os.kill(os.getpid(), signal.SIGTERM)

    def stopped_again(pid, sig):
        os.kill(os.getpid(), signal.SIGTERM)     # a second stop as the cleanup starts
        real_group_end(pid, sig)

    old = signal.getsignal(signal.SIGTERM)
    integrate.unwind_on_sigterm()
    monkeypatch.setattr(subprocess, "Popen", StoppedOnceRunning)
    monkeypatch.setattr(os, "killpg", stopped_again)
    started = time.monotonic()
    try:
        with pytest.raises(SystemExit):
            integrate.git(tmp_path, "-c", alias, "slow", timeout=60)
    finally:
        signal.signal(signal.SIGTERM, old)
    assert time.monotonic() - started < 15                              # not left waiting on the slow child
    assert pidfile.exists() and _gone_soon(int(pidfile.read_text()))
    assert signal.pthread_sigmask(signal.SIG_BLOCK, set()) == set()


def test_fail_verdict_matches_landing_that_needed_main_side_fixes(fx):
    """When shadow fails a raw handoff and main only lands it after adding main-side fix commits
    on top of the cherry-picked handoff (like b7edb74004), main_fixed_landings detects it and
    compare() counts the fail verdict as agreement; bookkeeping-only commits and batch neighbors
    do not mask a real disagreement."""
    repo = fx["repo"]
    pre = git(repo, "rev-parse", "main")
    # Case 1: handoff A cherry-picked cleanly + bookkeeping-only commit (COUNT.md, implementation-plan.md).
    a_pick = commit(repo, {"src/a.c": "int a(void) { return 1; }\n"}, "integrate A")
    a_main = commit(repo, {"COUNT.md": "count: 1\n", "todo/implementation-plan.md": "plan\n"}, "todo: sync plan")
    # Case 2: handoff B cherry-picked + bookkeeping + real main-side code/test fix commit (b7edb74004 shape).
    pre_b = a_main
    b_pick = commit(repo, {"src/b.c": "int b(void) { return 2; }\n"}, "integrate B")
    commit(repo, {"COUNT.md": "count: 2\n"}, "todo: sync plan for B")
    b_main = commit(repo, {"src/kernel/sched/irql.c": "/* main-side fix */\n"}, "irql: main-side fix")
    # Case 3: batch neighbors C and D cherry-picked together, no extra main-side fix commits.
    pre_cd = b_main
    c_pick = commit(repo, {"src/c.c": "int c(void) { return 3; }\n"}, "integrate C")
    d_pick = commit(repo, {"src/d.c": "int d(void) { return 4; }\n"}, "integrate D")
    hos = {
        "A": _landed(pre, a_main, a_pick),
        "B": _landed(pre_b, b_main, b_pick),
        "C": _landed(pre_cd, d_pick, c_pick),
        "D": _landed(pre_cd, d_pick, d_pick),
    }
    fixed = integrate.main_fixed_landings(repo, hos, ["A", "B", "C", "D"])
    assert fixed == {"B"}

    # Compare: fail on A (no main-side fixes) disagrees; fail on B (main-side fix) agrees.
    obs_a = {**_obs("A", "fail", reason="check"), "base": pre, "head_sha": hos["A"]["head_sha"]}
    obs_b = {**_obs("B", "fail", reason="check"), "base": pre_b, "head_sha": hos["B"]["head_sha"]}
    rec = integrate.compare([obs_a, obs_b], hos, main_fixed=fixed)
    by_id = {r["handoff"]: r for r in rec["rows"]}
    assert by_id["A"]["result"] == "disagree"
    assert by_id["B"]["result"] == "agree"
    assert by_id["B"]["why"] == "main landed with main-side fixes"
    assert rec["counted"] == 1
    assert [r["handoff"] for r in rec["disagreements"]] == ["A"]


def test_remerge_undecidable_landing_is_excluded_and_earlier_counted_verdict_persists(fx, monkeypatch):
    """(a) An undecidable re-merge landing is excluded as uncounted (not a disagreement), and an
    earlier counted verdict is preserved in counted-verdicts.json when main later moves on."""
    repo = fx["repo"]
    state = fx["state"]
    state.mkdir(parents=True, exist_ok=True)
    # 1. Direct compare(): re-merge conflict reason -> uncounted (0 disagreements), NOT unresolved.
    records = [_obs("h1", "land")]
    hos = _ho("h1", "landed")
    rec_u = integrate.compare(
        records, hos,
        undecided={"h1": "its change does not stand on the fetched main: worker changes to 'src/x.c' cannot be re-merged onto deadbeef"},
    )
    assert rec_u["counted"] == 0 and rec_u["disagreements"] == []
    assert rec_u["rows"][0]["result"] == "uncounted"

    # 2. _judge(): landing whose file is later edited on main (conflict on tip) is undecided in
    #    landing_outcomes() and excluded as uncounted (0 disagreements) by compare().
    pre = commit(repo, {"src/task.c": "int f(void) {\n    return 1;\n}\n"}, "pre")
    landed = commit(repo, {"src/task.c": "int f(void) {\n    return 2;\n}\n"}, "land h1")
    commit(repo, {"src/task.c": "int f(void) {\n    return 3;\n}\n"}, "later main edit on task.c")
    _publish(repo)
    undone_2, undecided_2 = _outcomes(repo, {"H": _landed(pre, landed, landed)})
    assert not undone_2 and "H" in undecided_2 and "cannot be re-merged onto" in undecided_2["H"]

    # 3. _compare(): once counted on an earlier main, a later undecided result does NOT erase the verdict,
    #    while an actual revert in `reverted` still overrides it.
    h_meta = _landed(pre, landed, landed)
    obs = [{**_obs("H", "land"), "base": pre, "head_sha": h_meta["head_sha"]}]
    integrate.write_ledger(state, obs)
    monkeypatch.setattr(integrate, "read_handoffs", lambda r: {"H": h_meta})
    monkeypatch.setattr(integrate, "landing_outcomes", lambda *a, **kw: (set(), {}))
    rec1 = integrate._compare(state, repo)
    assert rec1["counted"] == 1 and rec1["disagreements"] == []

    # Main moves on and landing_outcomes reports H as undecided -> earlier counted verdict is preserved.
    monkeypatch.setattr(integrate, "published_tip", lambda r: "f" * 40)
    monkeypatch.setattr(
        integrate, "landing_outcomes",
        lambda *a, **kw: (set(), {"H": "its change does not stand on the fetched main: cannot be re-merged onto ffff"}),
    )
    rec2 = integrate._compare(state, repo)
    assert rec2["counted"] == 1 and rec2["disagreements"] == []

    # If main actually reverts H, reverted wins over the sticky cache.
    monkeypatch.setattr(integrate, "published_tip", lambda r: "e" * 40)
    monkeypatch.setattr(integrate, "landing_outcomes", lambda *a, **kw: ({"H"}, {}))
    rec3 = integrate._compare(state, repo)
    assert rec3["counted"] == 0 and [r["handoff"] for r in rec3["disagreements"]] == ["H"]


def test_tree_dirty_ignores_gitignored_check_outputs_like_compile_commands(fx):
    """(b) Git-ignored files written by checks (e.g. compile_commands.json, hook state) do not make
    _clean_check_tree() or tree_dirty_detail() report the candidate dirty; untracked non-ignored files do."""
    repo = fx["repo"]
    head = commit(repo, {".gitignore": "compile_commands.json\n.claude/state/\n.claude/overnight/\n"}, "gitignore")
    (repo / "compile_commands.json").write_text("[]\n")
    (repo / ".claude" / "state").mkdir(parents=True, exist_ok=True)
    (repo / ".claude" / "state" / "session.json").write_text("{}\n")
    assert integrate._restore_and_check_dirty(repo, head) == ""
    assert integrate.tree_dirty_detail(repo, head) == ""
    assert integrate.tree_dirty(repo, head) is False

    # Untracked non-ignored file still marks the tree dirty.
    (repo / "stray.c").write_text("int x;\n")
    assert integrate.tree_dirty_detail(repo, head).startswith("untracked:")
    assert integrate.tree_dirty(repo, head) is True
