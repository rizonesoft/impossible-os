"""The request ledger (scripts/watcher/request_ledger.py): a request's stage is read from the work, not from its closing."""
import datetime
import json
import pathlib
import subprocess
import sys
import threading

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
        return list(rl.stale(rl.ledger(self.base, "2026-12-16"), NOW, lambda lane: ID))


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


def test_the_answer_sent_just_before_the_close_tells_the_sender(world):
    """2026-12-19: Heliograph answered, then closed the request, and was still named as not having told anyone."""
    world.row("SDK", "x")
    world.post("1797448269313114-aaaaaa", "impossible/apps", "impossible/calculator", "answer", "11:00", ID)
    world.step("done", "13:00")
    assert "was not told" in world.stale()[0]              # two hours before: that one said it was planned
    world.post("1797448269313114-bbbbbb", "impossible/apps", "impossible/calculator", "answer", "12:58", ID)
    assert not [a for a in world.stale() if "was not told" in a]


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
    world.step("done", "13:00")
    assert rl.ledger(world.base, "2026-12-17") == []
    world.post("1797448269313113-bbbbbb", "impossible/main", "conclave-sdk/main", "request", "12:00")
    assert len(rl.ledger(world.base, "2026-12-16")) == 1


def test_an_open_request_is_followed_whatever_its_age(world):
    """2026-12-18: eleven requests taken since November were never closed, and the start date hid them all."""
    assert len(rl.ledger(world.base, "2027-01-01")) == 1
    world.step("taken", "13:00")
    assert len(rl.ledger(world.base, "2027-01-01")) == 1


def test_a_taken_request_with_a_row_is_planned_and_named_once_the_row_ships(world):
    world.step("taken", "11:00")
    world.row("SDK", " ")
    assert (world.stage(), world.stale()) == ("planned", [])
    world.row("SDK", "x")
    assert world.stale() == [f"its row shipped and it was never closed: impossible/apps: a symbol ({ID})"]


def test_an_unread_request_its_inbox_leaves_out_is_named_so(world):
    """2026-12-18: 130 stale notes filled impossible/main's inbox, and an open request never appeared in it."""
    reqs = rl.ledger(world.base, "2026-12-16")
    assert "does not show it" in list(rl.stale(reqs, NOW, lambda lane: "| old notes only"))[0]
    assert "does not show it" not in list(rl.stale(reqs, NOW, lambda lane: f"| {ID} ..."))[0]
    assert "does not show it" not in list(rl.stale(reqs, NOW, lambda lane: None))[0]   # helio cannot say: no claim


def test_a_request_to_a_lane_nobody_has_is_named(world):
    world.step("done", "13:00")
    world.post("1797448269313114-cccccc", "impossible/main", "impossible/lane-10", "handoff", "12:00")
    assert [a for a in world.stale() if "nobody will read it: impossible/lane-10" in a]


def test_what_programs_wait_for_and_nobody_asked_for_is_named(world):
    sdk_ref = "D05 " + "T01 \u00a7"
    row = "| P | 1 | \u00a7{} | it | -- | [{}] |\n"
    (world.base / "Calculator/tools").mkdir()
    (world.base / "Calculator/tools/sdk_needs.json").write_text(json.dumps(
        {"menus": {"sections": [sdk_ref + "12"]}, "text": {"sections": [sdk_ref + "11"]}}))
    (world.base / "Calculator/todo/01-x/TODO-01-y.md").write_text(
        row.format(3, " ").replace("| P |", "|", 1) + row.format(4, "x").replace("| P |", "|", 1)
        + "\n## 3. Paste\n\n**Needs:** display-session, menus, text\n\n## 4. Done\n\n**Needs:** menus\n")
    sdk = world.base / "SDK/todo/05-c"
    sdk.mkdir(parents=True)

    def roadmap(line=""):
        (sdk / "TODO-01-controls.md").write_text(
            "| 1 | \u00a711 | t | -- | [x] |\n| 2 | \u00a712 | m | -- | [ ] |\n\n## 11. T\n\n## 12. Menus\n\n" + line + "\n")
        return list(rl.unasked(world.base, world.store))
    assert roadmap() == ["never asked: 1 open section(s) of Calculator wait for SDK " + sdk_ref + "12, which is not built, and no request names it"]
    assert roadmap("**Requested-by:** impossible/calculator 1") == []
    post = world.store / f"{ID}.post"
    post.write_text(post.read_text() + "please build D05 " + "T01 section 12\n")
    assert roadmap() == []


def test_the_watchers_own_address_is_read(world):
    world.step("done", "13:00")
    world.post("1797448269313114-dddddd", "impossible/main", "impossible/watcher", "request", "12:00")
    assert not [a for a in world.stale() if "nobody will read it" in a]


def test_a_finding_its_lane_never_opened_is_named_once_for_each_sender(world):
    for n, sender in ((1, "impossible/fonts"), (2, "impossible/fonts"), (3, "cadence/ryan-cooper"), (4, "conclave-sdk/main")):
        world.post(f"179744826931312{n}-dddddd", sender, "impossible/apps", "finding", "11:00")

    def found(now=NOW):
        return list(rl.unread_findings(world.store, "2026-12-16", now))
    assert len(found()) == 1 and found()[0].startswith("2 finding(s) from impossible/fonts not opened: impossible/apps")
    assert found(NOW - datetime.timedelta(hours=20)) == []                                # a day to read it
    (world.store / "1797448269313121-dddddd.seen.impossible+main+s").write_text("")       # another lane's look is not a read
    assert found()[0].startswith("2 ")
    for n in (1, 2):
        (world.store / f"179744826931312{n}-dddddd.seen.impossible+apps+s").write_text("")
    assert found() == []


def test_a_finding_a_lane_sent_to_itself_is_named_within_the_hour(world):
    world.post("1797448269313131-eeeeee", "impossible/apps", "impossible/apps", "finding", "11:00")
    sent = datetime.datetime(2026, 12, 16, 11, 0, tzinfo=datetime.timezone.utc)
    assert list(rl.unread_findings(world.store, "2026-12-16", sent + datetime.timedelta(minutes=50))) == []
    assert "from impossible/apps not opened: impossible/apps" in \
        list(rl.unread_findings(world.store, "2026-12-16", sent + datetime.timedelta(minutes=70)))[0]


def test_a_message_id_shown_in_an_example_owns_nothing(world):
    world.step("done", "13:05")
    (world.base / "SDK/todo/01-x/TODO-01-y.md").write_text(f"## 7. It\n\n```\n> **Requested-by:** x {ID}\n```\n")
    assert world.stage() == "closed"


def test_a_requested_section_left_for_newer_ones_is_named(world):
    def roadmap(tick, newer, note=""):
        (world.base / "SDK/todo/01-x/TODO-01-y.md").write_text(
            f"| 1 | {SIGN}7 | it | -- | [{tick}] |\n| 2 | {SIGN}8 | next | -- | [ ] |\n\n"
            f"## 7. It\n\n> **Started:** 2026-12-17T07:00Z\n\n**Requested-by:** impossible/calculator {ID}\n{note}\n"
            f"## 8. Next\n\n" + (f"> **Started:** {newer}\n" if newer else ""))
        return list(rl.begun(world.base, NOW))
    assert "begun 5 h ago and not finished, with 1 newer" in roadmap(" ", "2026-12-17T10:00Z")[0]
    assert roadmap("x", "2026-12-17T10:00Z") == []
    assert roadmap(" ", "") == []
    assert roadmap(" ", "2026-12-17T06:00Z") == []
    assert roadmap(" ", "2026-12-17T10:00Z", "**Parked 2026-12-17:** waits") == []


def test_a_roadmap_file_that_names_no_followed_request_is_not_taken_apart(world, monkeypatch):
    """Taking 49 roadmaps apart was most of a check's time, and on a busy PC the check ran out of it (2026-12-25)."""
    world.step("taken", "13:00")
    world.row("SDK", " ")
    other = "1797000000000009-abcdef"
    (world.base / "SDK/todo/01-x/TODO-02-z.md").write_text(f"## 1. Else\n\n> **Requested-by:** x {other}\n")
    split, seen = rl.todo_fence.section_blocks, []
    monkeypatch.setattr(rl.todo_fence, "section_blocks", lambda text, **kw: seen.append(text) or split(text, **kw))
    assert world.stage() == "planned"
    assert len(seen) == 1 and ID in seen[0]


def test_an_id_is_found_at_a_line_start_and_never_inside_a_longer_number():
    assert rl.ID.findall(f"{ID}\n({ID}) 9{ID} x{ID} {ID}0") == [ID, ID]


def test_the_inboxes_are_asked_beside_each_other():
    """35 helio starts in a row outlasted the recorder's minute on a busy PC, and the check gave no answer (2026-12-27)."""
    both = threading.Barrier(2, timeout=10)            # passes only while two views are open at the same time

    def view(lane):
        both.wait()
        return ID if lane == "impossible/a" else "| old notes only"

    reqs = [{"id": ID, "to": lane, "subject": "a symbol", "sent": "2026-12-16T12:00:00Z", "state": "open", "stage": "delivered",
             "served": True} for lane in ("impossible/a", "impossible/b")]
    assert ["does not show it" in line for line in rl.stale(reqs, NOW, view)] == [False, True]
