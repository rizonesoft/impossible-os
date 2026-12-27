#!/usr/bin/env python3
"""Where each Heliograph request between the Impossible projects stands, from the sender's ask to its use.

Nothing is recorded here: Heliograph's store has who asked whom, when it was taken, closed and landed; a roadmap line
`Requested-by: <sender> <message id>` names the row that owns it; a program's sdk.json names the SDK it uses. A closed
request says only that somebody dealt with it, so the stage is read from the work:

  delivered      open, nobody took it
  acknowledged   taken, and no roadmap row owns it
  refused
  closed         done, with no row and no commit to show for it
  planned        taken or done, and an open roadmap row owns it
  implemented    its row is ticked, or a commit was named, that is not on the owner's main yet
  published      the commit is on the owner's main
  adopted        every program that tracks it pins an SDK that has the commit

A request that is still open or taken is followed whatever its age; --since leaves out older closed ones only.

  request_ledger.py [--since YYYY-MM-DD] [--json]     the table
  request_ledger.py --stale                           what needs a follow-up, one line each, nothing when all is well
"""
import argparse
import concurrent.futures
import datetime
import functools
import json
import os
import pathlib
import re
import subprocess
import sys

ROOT = pathlib.Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "scripts"))
import todo_fence  # noqa: E402

BASE = pathlib.Path(os.environ.get("REQUEST_LEDGER_BASE") or ROOT.parent)
START = "2026-12-16"                                   # the rule that a large request becomes a row began here
OPEN_H, TAKEN_H, ADOPT_H, FINDING_H, BEGUN_H = 1, 24, 72, 24, 3              # one hour unread: on 2026-12-18 one waited nearly three unnoticed
# An id is the time in microseconds, so it opens with 1 until 2033. A pattern that opens with a plain character is found
# many times faster than one that opens with a boundary, and this one reads every roadmap of every project.
ID = re.compile(r"1(?<!\w1)\d{15}-[0-9a-f]{6}\b")


def when(stamp):
    return datetime.datetime.fromisoformat(stamp.replace("Z", "+00:00"))


@functools.lru_cache(maxsize=None)                      # a check asks for each post three times, and a store file never changes
def head(path):
    """The `key: value` lines of one store file, to its first empty line."""
    out = {}
    with path.open(encoding="utf-8", errors="replace") as lines:
        for line in lines:
            line = line.rstrip("\n")
            if not line:
                break
            key, _, value = line.partition(": ")
            out[key.rstrip(":")] = value.strip()
    return out


def requests(store, since):
    found = {}
    for post in sorted(store.glob("*.post")):
        h = head(post)
        if h.get("kind") in ("request", "handoff") and h.get("to", "").startswith("impossible/"):
            found[h["id"]] = {"id": h["id"], "from": h["from"], "to": h["to"], "subject": h["subject"], "sent": h["time"],
                              "acknowledged": None, "closed": None, "state": "open", "commits": [], "answered": False}
    for link in sorted(store.glob("*.link.*")):
        r, h = found.get(link.name.split(".")[0]), None
        if r:
            h = head(link)
            r["state"] = h.get("state", r["state"])
            if r["state"] == "taken":
                r["acknowledged"] = r["acknowledged"] or h.get("time")
            r["closed"] = h.get("time") if r["state"] in ("done", "refused") else None
    for landed in store.glob("*.landed.*"):
        r = found.get(landed.name.split(".")[0])
        if r:
            r["commits"].append(landed.name.rsplit(".", 1)[1])
    for post in store.glob("*.post"):                  # an answer names the request it belongs to
        h = head(post)
        r = found.get(h.get("re", ""))
        # An earlier answer says it is planned; the one sent as the request was closed says it shipped, in either order.
        if r and h.get("from") == r["to"] and r["closed"] and when(h["time"]) > when(r["closed"]) - datetime.timedelta(minutes=10):
            r["answered"] = True
    return [r for r in found.values() if r["sent"] >= since or r["state"] in ("open", "taken")]


def inbox(lane):
    """What LANE's own inbox view prints, or None when helio cannot say. Listing marks nothing as seen."""
    try:
        done = subprocess.run(["helio", "--as", lane], capture_output=True, text=True, timeout=10)
    except (OSError, subprocess.SubprocessError):
        return None
    return done.stdout if done.returncode == 0 else None


def unread_findings(store, since, now):
    """One line for each project that has not opened what another Impossible project found in its work, a day on. CI notes
    are left out: they come from outside, and a red build is followed where it runs."""
    left = {}
    for post in sorted(store.glob("*.post")):
        h = head(post)
        if h.get("kind") != "finding" or h.get("time", "") < since or not h.get("from", "").startswith("impossible/") \
                or not h.get("to", "").startswith("impossible/"):
            continue
        sent = datetime.datetime.fromisoformat(h["time"].replace("Z", "+00:00"))
        # One sent to its own lane wakes nobody else, so it is named within the hour (2026-12-18: a runner reported a fault
        # in a gate it may not touch to itself, and its section would have waited for ever).
        wait = OPEN_H if h["from"] == h["to"] else FINDING_H
        if (now - sent).total_seconds() > wait * 3600 and not any(store.glob(f"{h['id']}.seen.{h['to'].replace('/', '+')}*")):
            left.setdefault((h["to"], h["from"]), []).append(h)
    for (to, sender), notes in left.items():
        yield f"{len(notes)} finding(s) from {sender} not opened: {to}: {notes[0]['subject'][:70]} ({notes[0]['id']})"


def git(repo, *args):
    return subprocess.run(["git", "-C", str(repo), *args], capture_output=True, text=True, timeout=30)


def checkouts(base):
    """lane -> the checkout that answers for it. Programs without a lane of their own sit in the SDK's, so the SDK is named."""
    lanes = {"impossible/apps": base / "SDK", "impossible/main": base / "OS"}
    for conf in sorted(base.glob("*/helio.conf")):
        lane = re.search(r"^lane: *(\S+)", conf.read_text(encoding="utf-8"), re.M)
        if lane and not re.match(r"impossible-os-", conf.parent.name):
            lanes.setdefault(f"impossible/{lane[1]}", conf.parent)
    return lanes


WATCHER = "impossible/watcher"                             # the watcher's own address: no repository has it, and it reads this ledger


def ticked(text, section):
    """Whether a section's Implementation Order row is ticked. The section is the `\u00a7N` cell in most files and the
    second cell, `N`, in this repository's; a first cell `N` is an order number and is never taken for a section."""
    end = r"\s*\|[^\n]*\|\s*\[(.)\]\s*\|\s*$"
    row = re.search(rf"^\|[^|\n]*\|\s*\u00a7{section}{end}", text, re.M) or \
        re.search(rf"^\|[^|\n]*\|\s*{section}{end}", text, re.M)
    return bool(row and row[1] == "x")


def mentions(repo, wanted=None):
    """message id -> [(file, section number, whether its row is ticked)] over a checkout's roadmap, for the ids in WANTED
    (None: every one). A file that names none of them is not split into sections: over 49 checkouts that was most of a
    check's time, and on a busy PC the check ran past the recorder's limit (2026-12-25)."""
    out = {}
    for path in sorted(repo.glob("todo/*/TODO-*.md")):
        text = path.read_text(encoding="utf-8", errors="replace")
        named = set(ID.findall(text))
        if not (named if wanted is None else named & wanted):
            continue
        rows = "\n".join(line for line in text.splitlines() if line.startswith("|"))
        # The shared splitter decides what a section is, and leaves out an example in a code fence.
        for section, _, lines in todo_fence.section_blocks(text, unmasked=True):
            idents = [i for i in ID.findall("\n".join(lines)) if wanted is None or i in wanted]
            done = bool(idents) and ticked(rows, section)
            for ident in idents:
                out.setdefault(ident, []).append((path.relative_to(repo).as_posix(), section, done))
    return out


@functools.lru_cache(maxsize=None)
def history(repo, tip):
    """Every commit of TIP, read once; empty when the checkout does not have it."""
    return frozenset(git(repo, "rev-list", tip, "--").stdout.split())


def has(repo, commit, tip):
    if len(commit) == 40:
        return commit in history(repo, tip)
    return git(repo, "merge-base", "--is-ancestor", commit, tip).returncode == 0


def ledger(base, since, store=None):
    head.cache_clear()                                 # each ledger reads the disk as it stands
    history.cache_clear()
    reqs, lanes = requests(store or base / "Heliograph-signals/messages", since), checkouts(base)
    wanted = {r["id"] for r in reqs}
    notes = {lane: mentions(repo, wanted) for lane, repo in lanes.items() if repo.is_dir()}
    for r in reqs:
        owner = lanes.get(r["to"])
        rows = notes.get(r["to"], {}).get(r["id"], [])
        r["row"] = "; ".join(f"{f} section {n}" for f, n, _ in rows)
        users = {lane for lane, ids in notes.items() if lane != r["to"] and r["id"] in ids}
        r["consumers"] = {}
        r["served"] = r["to"] in lanes or r["to"] == WATCHER
        if r["state"] in ("open", "taken", "refused"):
            r["stage"] = {"open": "delivered", "taken": "acknowledged"}.get(r["state"], "refused")
            if r["state"] == "taken" and rows:
                r["stage"] = "shipped" if all(ticked for _, _, ticked in rows) else "planned"
            continue
        done = bool(rows) and all(ticked for _, _, ticked in rows)
        r["stage"] = "implemented" if r["commits"] or done else "planned" if rows else "closed"
        if not (r["commits"] and owner and (not rows or done)):
            if rows and not done:                      # a commit that only wrote the plan is no implementation
                r["stage"] = "planned"
            continue
        if all(has(owner, c, "origin/main") for c in r["commits"]):
            r["stage"] = "published"
            for lane in sorted(users):
                pin = lanes[lane] / "sdk.json"
                if r["to"] == "impossible/apps" and pin.is_file():
                    commit = json.loads(pin.read_text(encoding="utf-8")).get("commit", "")
                    r["consumers"][lane] = all(has(owner, c, commit) for c in r["commits"])
            if r["consumers"] and all(r["consumers"].values()):
                r["stage"] = "adopted"
    return reqs


def stale(reqs, now, view=inbox):
    def hours(stamp):
        return (now - datetime.datetime.fromisoformat(stamp.replace("Z", "+00:00"))).total_seconds() / 3600

    def unread(r):
        return r["served"] and r["stage"] == "delivered" and hours(r["sent"]) > OPEN_H

    # One helio start for each lane, a few beside each other: 35 in a row took most of the recorder's minute on a busy PC,
    # and twice on 2026-12-27 the check ended with no answer.
    lanes = sorted({r["to"] for r in reqs if unread(r)})
    with concurrent.futures.ThreadPoolExecutor(6) as pool:
        views = dict(zip(lanes, pool.map(view, lanes)))

    def hidden(r):
        """Whether the lane's own inbox leaves the request out: old notes fill the view, and its session never sees it."""
        return views[r["to"]] is not None and r["id"] not in views[r["to"]]
    for r in reqs:
        what = f"{r['to']}: {r['subject'][:70]} ({r['id']})"
        if r["state"] in ("open", "taken") and not r["served"]:
            yield f"no repository has the lane it was sent to, so nobody will read it: {what}"
        elif unread(r):
            yield f"unread {hours(r['sent']):.0f} h{', and its inbox does not show it behind old notes' if hidden(r) else ''}: {what}"
        elif r["stage"] == "shipped":
            yield f"its row shipped and it was never closed: {what}"
        elif r["stage"] == "acknowledged" and hours(r["acknowledged"] or r["sent"]) > TAKEN_H:
            yield f"taken {hours(r['acknowledged'] or r['sent']):.0f} h and not closed: {what}"
        elif r["stage"] == "implemented" and r["row"] and not r["answered"]:
            yield f"its row shipped and {r['from']} was not told: {what}"
        elif r["stage"] == "published" and hours(r["closed"]) > ADOPT_H:
            for lane, uses in r["consumers"].items():
                if not uses:
                    yield f"published, {lane} still pins an older SDK: {what}"


def unasked(base, store=None):
    """One line for each SDK section that open sections of the programs wait for, that is not built and that nobody asked for.
    A program names its waits on its Needs lines and ties them to SDK sections in tools/sdk_needs.json; the SDK puts a row
    first only when it was asked for. On 2026-12-20 nine sections of three programs waited for menus and dialogs, Minesweeper
    had nothing else left, and no request had ever been sent."""
    sdk, waits = base / "SDK", {}
    for conf in sorted(base.glob("*/tools/sdk_needs.json")):
        repo, needs = conf.parents[1], json.loads(conf.read_text(encoding="utf-8"))
        for path in sorted(repo.glob("todo/*/TODO-*.md")):
            text = path.read_text(encoding="utf-8", errors="replace")
            for n, _, lines in todo_fence.section_blocks(text, unmasked=True):
                said = next((m[1] for line in lines if (m := re.match(r"\*\*Needs:\*\* (.+)", line))), "")
                if not said or not re.search(rf"^\|[^|\n]*\|\s*\u00a7{n}\s*\|[^\n]*\[ \]\s*\|\s*$", text, re.M):
                    continue
                for ref in {s for k in said.split(",") for s in needs.get(k.strip(), {}).get("sections", [])}:
                    waits.setdefault(ref, {}).setdefault(repo.name, set()).add(f"{path.name[:7]} {n}")
    asked = "\n".join(p.read_text(encoding="utf-8", errors="replace") for p in (store or base / "Heliograph-signals/messages").glob("*.post")
                      if head(p).get("kind") == "request" and head(p).get("to") == "impossible/apps")
    for ref, by in sorted(waits.items(), key=lambda w: (-sum(map(len, w[1].values())), w[0])):
        m = re.fullmatch(r"D(\d\d) T(\d\d) \u00a7(\d+)", ref)
        path = next(iter(sdk.glob(f"todo/{m[1]}-*/TODO-{m[2]}-*.md")), None) if m else None
        if path is None:
            yield f"never asked: {ref} is named by {', '.join(by)} and the SDK has no such section"
            continue
        text = path.read_text(encoding="utf-8", errors="replace")
        body = next(("\n".join(lines) for n, _, lines in todo_fence.section_blocks(text, unmasked=True) if n == int(m[3])), "")
        if ticked(text, int(m[3])) or "**Requested-by:**" in body or re.search(
                rf"D{m[1]} T{m[2]} (?:\u00a7|s|section ){m[3]}(?!\d)", asked):
            continue
        yield (f"never asked: {sum(map(len, by.values()))} open section(s) of {', '.join(sorted(by))} wait for SDK {ref}, "
               "which is not built, and no request names it")


def begun(base, now):
    """One line for each requested section that was begun, is still open and not parked, and was left for newer ones. On 2026-12-19 the SDK
    began new sections over four requested ones whose reviews had gaps, and the watcher reported those as waiting for a build."""
    for lane, repo in checkouts(base).items():
        started = []
        for path in sorted(repo.glob("todo/*/TODO-*.md")):
            text = path.read_text(encoding="utf-8", errors="replace")
            if "**Started:**" not in text:
                continue
            for n, _, lines in todo_fence.section_blocks(text, unmasked=True):
                body = "\n".join(lines)
                at = re.search(r"^> \*\*Started:\*\* (\d{4}-\d\d-\d\dT\d\d:\d\d(?::\d\d)?Z)", body, re.M)
                if at:
                    started.append((when(at[1]), f"{path.parent.name[:2]}/{path.name[:7]} section {n}",
                                    "**Requested-by:**" in body and "**Parked " not in body and not ticked(text, n)))
        for at, name, owed in started:
            newer = sum(other > at for other, _, _ in started)
            if owed and newer and (now - at).total_seconds() > BEGUN_H * 3600:
                yield (f"requested, begun {(now - at).total_seconds() / 3600:.0f} h ago and not finished, with {newer} newer begun "
                       f"since: {lane} {name}. Read its review before saying what it waits for")


def main(argv=None):
    ap = argparse.ArgumentParser(description="where each request between the Impossible projects stands")
    ap.add_argument("--since", default=START)
    ap.add_argument("--json", action="store_true")
    ap.add_argument("--stale", action="store_true")
    args = ap.parse_args(argv)
    reqs = ledger(BASE, args.since)
    if args.stale:
        now = datetime.datetime.now(datetime.timezone.utc)
        for line in stale(reqs, now):
            print(f"ALERT request {line}")
        for line in unread_findings(BASE / "Heliograph-signals/messages", args.since, now):
            print(f"ALERT message {line}")
        for line in unasked(BASE):
            print(f"ALERT need {line}")
        for line in begun(BASE, now):
            print(f"ALERT section {line}")
    elif args.json:
        print(json.dumps(reqs, indent=1))
    else:
        for r in reqs:
            print(" | ".join([r["id"], r["from"], r["to"], r["stage"], f"sent {r['sent'][5:16]}",
                              f"ack {(r['acknowledged'] or 'none')[5:16] or 'none'}" if r["acknowledged"] else "ack none",
                              r["row"] or "no row", ",".join(c[:9] for c in r["commits"]) or "no commit", r["subject"][:70]]))
    return 0


if __name__ == "__main__":
    sys.exit(main())
