"""A worker handoff counts a scoped pass the way codex-dispatch.sh counted it.

lane_bus.py read the reviewer's declared HIGHEST from the transcript as the verdict, so a round whose only
P2s sat in settled code (counted P3, receipt highest P3, declared_highest P2) refused the handoff
(lane-3, 2026-12-02, the input-system section). receipt_counted_level recomputes the
counted level with scripts/review_scope.py.
"""
import importlib.util
import pathlib

HERE = pathlib.Path(__file__).resolve().parent
BUS = HERE.parents[1] / "lane_bus.py"
FAILS = []


def check(name, cond):
    if not cond:
        FAILS.append(name)


def _bus():
    spec = importlib.util.spec_from_file_location("lane_bus_scoped_test", BUS)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def _resp(highest, scoped=None):
    text = "- [medium] P2: something in settled code (a.c:1)\n\n- HIGHEST: " + highest + "\n"
    if scoped is not None:
        text += "- SCOPED-HIGHEST: " + scoped + "\n"
    return text


def test_settled_p2_counts_as_scoped_level():
    bus = _bus()
    rec = {"declared_highest": "P2", "highest": "P3", "deep": False}
    level, why = bus.receipt_counted_level(_resp("P2", "P3"), "P2", rec, False)
    check("settled P2 outside kernel/boot counts P3", level == "P3" and why == "")


def test_deep_tier_counts_declared():
    bus = _bus()
    rec = {"declared_highest": "P2", "highest": "P2", "deep": True}
    level, _ = bus.receipt_counted_level(_resp("P2", "P3"), "P2", rec, False)
    check("kernel/boot tier counts the declared P2", level == "P2")


def test_declared_p1_always_counts():
    bus = _bus()
    rec = {"declared_highest": "P1", "highest": "P1", "deep": False}
    level, _ = bus.receipt_counted_level(_resp("P1", "none"), "P1", rec, False)
    check("a declared P1 counts whatever the scope says", level == "P1")


def test_missing_or_contradictory_scoped_line_refuses():
    bus = _bus()
    rec = {"declared_highest": "P2", "highest": "P3", "deep": False}
    level, why = bus.receipt_counted_level(_resp("P2"), "P2", rec, False)
    check("no SCOPED-HIGHEST line is incomplete", level == "" and why)
    level, why = bus.receipt_counted_level(_resp("P3", "P2"), "P3", {"declared_highest": "P3"}, False)
    check("a scoped level worse than declared is refused", level == "" and why)


def test_transcript_must_match_declared():
    bus = _bus()
    rec = {"declared_highest": "P3", "highest": "P3", "deep": False}
    level, why = bus.receipt_counted_level(_resp("P2", "P3"), "P2", rec, False)
    check("a receipt whose declared level disagrees with the transcript is refused", level == "" and why)


def test_unscoped_and_plan_use_the_transcript():
    bus = _bus()
    level, _ = bus.receipt_counted_level(_resp("P2"), "P2", {"highest": "P2"}, False)
    check("an unscoped receipt counts its HIGHEST", level == "P2")
    level, _ = bus.receipt_counted_level(_resp("P1"), "P1", {"declared_highest": "P1"}, True)
    check("a plan counts its HIGHEST", level == "P1")


if __name__ == "__main__":
    test_settled_p2_counts_as_scoped_level()
    test_deep_tier_counts_declared()
    test_declared_p1_always_counts()
    test_missing_or_contradictory_scoped_line_refuses()
    test_transcript_must_match_declared()
    test_unscoped_and_plan_use_the_transcript()
    if FAILS:
        for f in FAILS:
            print("FAIL:", f)
        raise SystemExit(1)
    print("test_lane_bus_scoped_receipt OK")
