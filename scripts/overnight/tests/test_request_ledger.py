"""The request ledger (scripts/watcher/request_ledger.py): a request's stage is read from the work, not from its closing."""
import datetime
import json
import pathlib
import subprocess
import sys

import pytest

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parents[2] / "watcher"))
import request_ledger as rl  # noqa: E402

ID = "1797448269313111-8dd579"
NOW = datetime.datetime(2026, 12, 17, 12, 0, tzinfo=datetime.timezone.utc)
SIGN = chr(0xA7)


def git(repo, *args):
    return subprocess.run(["git", "-c", "user.name=t", "-c", "user.email=t@example.invalid", "-C", str(repo), *args],
                          check=True, capture_output=True, text=True, timeout=30).stdout.strip()


class World:
    def __init__(self, base):
        self.base, self.store, self.links = base, base / "Heliograph-signals/messages", 0
        self.store.mkdir(parents=True)
        for name, lane in (("SDK", "apps"), ("Calculator", "calculator"), ("Notepad", "apps")):
            repo = base / name
            (repo / "todo/01-x").mkdir(parents=True)
            (repo / "helio.conf").write_text(f"project: impossible\nlane: {lane}\n")
            git(repo, "init", "-q", "-b", "main")
        self.old = self.commit("old")
        self.pin(self.old)
        self.post(ID, "impossible/calculator", "impossible/apps", "request", "12:00")

    def commit(self, text, publish=True):
        (self.base / "SDK/file").write_text(text)
        git(self.base / "SDK", "add", "file")
        git(self.base / "SDK", "commit", "-q", "-m", text)
        if publish:
            git(self.base / "SDK", "update-ref", "refs/remotes/origin/main", "HEAD")
        return git(self.base / "SDK", "rev-parse", "HEAD")

    def pin(self, commit):
        (self.base / "Calculator/sdk.json").write_text(json.dumps({"commit": commit}))

    def post(self, ident, sender, to, kind, at, re_=""):
        (self.store / f"{ident}.post").write_text(
            f"id: {ident}\ntime: 2026-12-16T{at}:00Z\nfrom: {sender}\nto: {to}\nkind: {kind}\nre: {re_}\nsubject: a symbol\n\nkind: fake\n")

    def step(self, state, at):
        (self.store / f"{ID}.link.{self.links:04}").write_text(f"by: x\ntime: 2026-12-16T{at}:00Z\nstate: {state}\nend: yes\n")
        self.links += 1

    def landed(self, commit):
        (self.store / f"{ID}.landed.{commit}").write_text("by: x\n")

    def row(self, repo, tick, order=1):
        (self.base / repo / "todo/01-x/TODO-01-y.md").write_text(
            f"| Order | Section | What | Depends | Status |\n| {order} | {SIGN}7 | it | -- | [{tick}] |\n| 7 | {SIGN}2 | other | -- | [x] |\n\n"
            f"## 7. It\n\n> **Requested-by:** impossible/calculator {ID}\n\n## 2. Other\n")

    def stage(self):
        return rl.ledger(self.base, "2026-12-16")[0]["stage"]

    def stale(self):
        return list(rl.stale(rl.ledger(self.base, "2026-12-16"), NOW))


@pytest.fixture
def world(tmp_path):
    return World(tmp_path)


def test_a_request_is_followed_from_delivery_to_use(world):
    assert world.stage() == "delivered"
    world.step("taken", "13:00")
    assert world.stage() == "acknowledged"
    world.row("SDK", " ")
    world.step("done", "13:05")
    assert world.stage() == "planned"
    planned = world.commit("the plan")
    world.landed(planned)
    assert world.stage() == "planned"                                  # the commit that filed the row is no implementation
    world.row("SDK", "x")
    world.row("Calculator", " ")
    assert world.stage() == "published"
    shipped = world.commit("the symbol", publish=False)
    world.landed(shipped)
    assert world.stage() == "implemented"                              # made, and not on the owner's main
    git(world.base / "SDK", "update-ref", "refs/remotes/origin/main", shipped)
    assert world.stage() == "published"                                # Calculator still pins the old SDK
    world.pin(shipped)
    assert world.stage() == "adopted"


def test_closed_without_row_or_commit_is_only_closed_and_refused_is_refused(world):
    world.step("taken", "13:00")
    world.step("done", "13:05")
    assert world.stage() == "closed"
    world.step("refused", "13:06")
    assert world.stage() == "refused"


def test_an_order_number_is_never_taken_for_the_section(world):
    world.step("done", "13:05")
    world.row("SDK", " ")                                              # order 7 is another section's, and ticked
    assert world.stage() == "planned"
    assert rl.ticked("| x | 34 | it | -- | [x] |\n", 34) and not rl.ticked("| 34 | 9 | it | -- | [x] |\n", 34)


def test_what_needs_a_follow_up(world):
    assert world.stale()[0].startswith("unread 24 h: impossible/apps")
    world.step("taken", "11:00")
    assert world.stale()[0].startswith("taken 25 h and not closed")
    world.row("SDK", "x")
    world.step("done", "13:00")
    assert world.stale() == [f"its row shipped and impossible/calculator was not told: impossible/apps: a symbol ({ID})"]
    world.post("1797448269313112-aaaaaa", "impossible/apps", "impossible/calculator", "answer", "14:00", ID)
    assert world.stale() == []


def test_a_program_that_never_moves_its_pin_is_named(world):
    world.step("done", "13:00")
    world.landed(world.commit("the symbol"))
    world.row("Calculator", " ")
    reqs = rl.ledger(world.base, "2026-12-16")
    assert list(rl.stale(reqs, NOW)) == []
    assert "impossible/calculator still pins an older SDK" in list(rl.stale(reqs, NOW + datetime.timedelta(days=4)))[0]


def test_older_requests_and_other_projects_are_left_out(world):
    assert rl.ledger(world.base, "2026-12-17") == []
    world.post("1797448269313113-bbbbbb", "impossible/main", "conclave-sdk/main", "request", "12:00")
    assert len(rl.ledger(world.base, "2026-12-16")) == 1


def test_a_message_id_shown_in_an_example_owns_nothing(world):
    world.step("done", "13:05")
    (world.base / "SDK/todo/01-x/TODO-01-y.md").write_text(f"## 7. It\n\n```\n> **Requested-by:** x {ID}\n```\n")
    assert world.stage() == "closed"
