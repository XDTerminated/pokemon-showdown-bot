# -*- coding: utf-8 -*-
"""Self-checks for tools/audit/session.py. Run either way:

    python tools/audit/test_session.py
    python -m pytest tools/audit/test_session.py
"""
import json
import math
import os
import sys
import tempfile

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import session  # noqa: E402


def _games(nums):
    return [(i, f"battle-gen9randombattle-{n}", "W") for i, n in enumerate(nums)]


def test_clip_to_overlap_clips_both_ends():
    # A ran 100..500, B ran 300..800: the shared window is [300, 500].
    ga = _games([100, 200, 300, 400, 500])
    gb = _games([300, 450, 600, 800])
    ca, cb = session.clip_to_overlap(ga, gb)
    assert [session.bid_num(b) for _, b, _ in ca] == [300, 400, 500]
    assert [session.bid_num(b) for _, b, _ in cb] == [300, 450]
    # Empty sides pass through untouched.
    assert session.clip_to_overlap([], gb) == ([], gb)


def test_implied_degenerate_records_are_nan():
    opps = [1300, 1350, 1400]
    for wins in (0, 3):
        elo, se = session.Session._implied(opps, wins)
        assert math.isnan(elo) and math.isnan(se)
    assert all(math.isnan(x) for x in session.Session._implied([], 0))
    # A normal record solves to something near the opponents' level.
    elo, se = session.Session._implied(opps, 2)
    assert 1300 < elo < 1600 and se > 0


def test_iter_decisions_splits_glued_rows():
    with tempfile.TemporaryDirectory() as d:
        p = os.path.join(d, "decisions.jsonl")
        with open(p, "w", encoding="utf-8") as f:
            f.write(json.dumps({"type": "decision", "battle": "b1", "turn": 1}))
            f.write(json.dumps({"type": "decision", "battle": "b2", "turn": 1}) + "\n")
            f.write("{not json\n")
            f.write(json.dumps({"type": "result", "battle": "b1", "result": "W"}) + "\n")
        rows = list(session.iter_decisions(p))
        assert [r["battle"] for r in rows] == ["b1", "b2", "b1"]
        assert [r["battle"] for r in session.iter_decisions(p, {"b2"})] == ["b2"]


def test_buckets_and_outcomes():
    with tempfile.TemporaryDirectory() as d:
        log = os.path.join(d, "out.txt")
        with open(log, "w", encoding="utf-8") as f:
            f.write("[battle] WON battle-gen9randombattle-1 x\n")
            f.write("[battle] LOST battle-gen9randombattle-2 x\n")
            f.write("[battle] TIED battle-gen9randombattle-3 x\n")
        res = session.outcomes(log)
        assert res == {"battle-gen9randombattle-1": True,
                       "battle-gen9randombattle-2": False}
        dec = os.path.join(d, "decisions.jsonl")
        rows = [
            {"type": "decision", "battle": "battle-gen9randombattle-1", "turn": 30,
             "hidden": 0, "ourAlive": 2, "oppAlive": 1, "pwin": 0.9},
            {"type": "decision", "battle": "battle-gen9randombattle-2", "turn": 10,
             "hidden": 1, "ourAlive": 1, "oppAlive": 1, "pwin": 0.2},
            # schema 2 (Step 2): stage id, null v/d on a shortcut row, and the
            # candidate table on a search row -- all must read through.
            {"type": "decision", "schema": 2, "stage": "gko", "reason": "guaranteed KO",
             "battle": "battle-gen9randombattle-2", "turn": 11, "choice": "move 1",
             "v": None, "d": None, "hidden": 1, "ourAlive": 1, "oppAlive": 1, "pwin": 0.3,
             "candidates": [], "chosen": "", "worldSeeds": [], "vetoedSwitches": []},
            {"type": "decision", "schema": 2, "stage": "mctsMix", "reason": "search mix v=1 d=2",
             "battle": "battle-gen9randombattle-2", "turn": 12, "choice": "move 2",
             "v": 1.0, "d": 2.0, "hidden": 1, "ourAlive": 1, "oppAlive": 1, "pwin": 0.4,
             "candidates": [{"key": "mearthquake", "visits": 10, "mixProb": 1.5,
                             "avgScore": 0.6, "worlds": [{"visits": 5, "avgScore": 0.6,
                                                          "mixProb": 0.75}] * 2}],
             "chosen": "mearthquake", "worldSeeds": [1, 2], "vetoedSwitches": [1]},
        ]
        with open(dec, "w", encoding="utf-8") as f:
            for r in rows:
                f.write(json.dumps(r) + "\n")
        eb = session.endgame_buckets(dec, set(res))
        assert eb["reach<=3"] == {"battle-gen9randombattle-1"}   # hidden==1 excluded
        assert eb["2v1-ahead"] == {"battle-gen9randombattle-1"}
        assert eb["true 1v1"] == set()
        lb = session.lead_buckets(dec, set(res))
        assert lb["held-lead@0.7"] == {"battle-gen9randombattle-1"}
        assert lb["+1-mon@t25"] == {"battle-gen9randombattle-1"}
        got = list(session.iter_decisions(dec))
        assert len(got) == 4
        assert got[2]["v"] is None and got[2]["stage"] == "gko"
        assert got[3]["candidates"][0]["worlds"][1]["mixProb"] == 0.75
        # the dedupe key tolerates a null v
        assert round(got[2].get("v") or 0, 3) == 0


if __name__ == "__main__":
    tests = [v for k, v in sorted(globals().items()) if k.startswith("test_")]
    for t in tests:
        t()
        print("ok", t.__name__)
    print(f"{len(tests)} checks passed")
