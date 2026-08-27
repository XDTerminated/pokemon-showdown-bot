# -*- coding: utf-8 -*-
"""Flatten schema-2 decisions.jsonl rows into a candidate table (plumbing for
the learning lanes of docs/learning-lanes.md; no training here).

Since Step 2 every search decision logs its root candidate table:
`candidates` = [{key, visits, mixProb, avgScore, worlds: [{visits, avgScore,
mixProb}]}], `chosen` (the played key), `worldSeeds`, plus the position
summary. This module turns that into one flat row per (decision, candidate):

    python tools/ml/candidate_table.py --decisions decisions.jsonl --out cand.csv
    python tools/ml/candidate_table.py --decisions decisions.jsonl --out cand.npz

CSV columns (one row per candidate):
    battle, turn, stage, decision (running id), key, kind (move/tera/switch),
    chosen (0/1), visits, mixProb, avgScore, visitShare, nWorlds,
    worldVisits_0..K-1, worldAvg_0..K-1, worldMix_0..K-1 (nan-padded to the
    largest K seen), v, d, pwin, ourAlive, oppAlive, hidden, ourHp, oppHp,
    ourSpecies, oppSpecies

Library:
    rows = list(iter_candidate_rows(path))          # dicts, one per candidate
    decisions = group_by_decision(rows)             # decision id -> [rows]
    flip_rate(decisions, alt_scores)                # the decision-flip metric

The decision-flip metric: given an alternative scoring of every candidate
(e.g. a new prior's score, a retrained value head's estimate, or the same
search with a gate toggled), `flip_rate` is the fraction of decisions where
the argmax of the alternative differs from the played row. It is the
pre-registered gate for the policy-prior lane: an offline accuracy gain that
does not flip decisions cannot change play (fix27 postmortem), and one that
flips a lot of them must be validated on the ladder, not by accuracy.
"""
import argparse
import csv
import json
import math
import os
import sys
from collections import defaultdict

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "audit"))
from session import iter_decisions  # noqa: E402

FIXED = ["battle", "turn", "stage", "decision", "key", "kind", "chosen", "visits", "mixProb",
         "avgScore", "visitShare", "nWorlds"]
CONTEXT = ["v", "d", "pwin", "ourAlive", "oppAlive", "hidden", "ourHp", "oppHp",
           "ourSpecies", "oppSpecies"]


def kind_of(key):
    if key.startswith("s"):
        return "switch"
    return "tera" if key.endswith("T") else "move"


def iter_candidate_rows(path, stages=None):
    """Yield one dict per (decision, candidate) for every schema-2 row with a
    non-empty candidate table. `stages` (a set) filters by stage id."""
    did = 0
    for r in iter_decisions(path):
        if r.get("type", "decision") != "decision" or not r.get("candidates"):
            continue
        if stages is not None and r.get("stage") not in stages:
            continue
        cands = r["candidates"]
        total = sum(float(c.get("visits") or 0) for c in cands) or 1.0
        our = r.get("our") or {}
        opp = r.get("opp") or {}
        for c in cands:
            worlds = c.get("worlds") or []
            yield {
                "battle": r.get("battle", ""),
                "turn": r.get("turn", 0),
                "stage": r.get("stage", ""),
                "decision": did,
                "key": c.get("key", ""),
                "kind": kind_of(c.get("key", "")),
                "chosen": 1 if c.get("key") == r.get("chosen") else 0,
                "visits": float(c.get("visits") or 0),
                "mixProb": float(c.get("mixProb") or 0),
                "avgScore": float(c.get("avgScore") or 0),
                "visitShare": float(c.get("visits") or 0) / total,
                "nWorlds": len(worlds),
                "worldVisits": [float(w.get("visits") or 0) for w in worlds],
                "worldAvg": [float(w.get("avgScore") or 0) for w in worlds],
                "worldMix": [float(w.get("mixProb") or 0) for w in worlds],
                "v": r.get("v"),
                "d": r.get("d"),
                "pwin": r.get("pwin"),
                "ourAlive": r.get("ourAlive"),
                "oppAlive": r.get("oppAlive"),
                "hidden": r.get("hidden"),
                "ourHp": our.get("hp"),
                "oppHp": opp.get("hp"),
                "ourSpecies": our.get("species", ""),
                "oppSpecies": opp.get("species", ""),
            }
        did += 1


def group_by_decision(rows):
    """decision id -> [candidate rows] (insertion order preserved)."""
    by = defaultdict(list)
    for row in rows:
        by[row["decision"]].append(row)
    return by


def flip_rate(decisions, alt_scores, played_key="chosen"):
    """Fraction of decisions whose alternative argmax differs from the played
    row. `alt_scores(row) -> float` scores one candidate row (higher = better);
    decisions with fewer than two candidates are skipped. Returns
    (rate, flipped, counted)."""
    flipped = counted = 0
    for rows in decisions.values():
        if len(rows) < 2:
            continue
        played = [r for r in rows if r[played_key]]
        if not played:
            continue
        best = max(rows, key=alt_scores)
        counted += 1
        if best["key"] != played[0]["key"]:
            flipped += 1
    return (flipped / counted if counted else float("nan")), flipped, counted


def search_disagreement(rows):
    """Per-decision weight for the policy-prior lane: how much the search's
    equilibrium mix disagrees with a visit-proportional (prior-like) choice.
    1 - mixProb share of the visit-best row, in [0, 1]: 0 when the mix and
    the visits agree on one row, high when the search spread its mass."""
    if not rows:
        return 0.0
    total_mix = sum(r["mixProb"] for r in rows) or 1.0
    best = max(rows, key=lambda r: r["visits"])
    return 1.0 - best["mixProb"] / total_mix


def write_csv(rows, out):
    rows = list(rows)
    k = max((r["nWorlds"] for r in rows), default=0)
    cols = FIXED + [f"worldVisits_{i}" for i in range(k)] + [f"worldAvg_{i}" for i in range(k)] + \
        [f"worldMix_{i}" for i in range(k)] + CONTEXT
    with open(out, "w", encoding="utf-8", newline="") as f:
        w = csv.writer(f)
        w.writerow(cols)
        for r in rows:
            pad = lambda xs: xs + [math.nan] * (k - len(xs))  # noqa: E731
            w.writerow([r[c] for c in FIXED] + pad(r["worldVisits"]) + pad(r["worldAvg"]) +
                       pad(r["worldMix"]) + [r[c] for c in CONTEXT])
    return len(rows), k


def write_npz(rows, out):
    import numpy as np
    rows = list(rows)
    k = max((r["nWorlds"] for r in rows), default=0)

    def pad(xs):
        return xs + [math.nan] * (k - len(xs))

    num = {c: np.array([float(r[c]) if r[c] is not None else math.nan for r in rows])
           for c in ["turn", "decision", "chosen", "visits", "mixProb", "avgScore", "visitShare",
                     "nWorlds", "v", "d", "pwin", "ourAlive", "oppAlive", "hidden", "ourHp",
                     "oppHp"]}
    num["worldVisits"] = np.array([pad(r["worldVisits"]) for r in rows]).reshape(len(rows), k)
    num["worldAvg"] = np.array([pad(r["worldAvg"]) for r in rows]).reshape(len(rows), k)
    num["worldMix"] = np.array([pad(r["worldMix"]) for r in rows]).reshape(len(rows), k)
    text = {c: np.array([str(r[c]) for r in rows])
            for c in ["battle", "stage", "key", "kind", "ourSpecies", "oppSpecies"]}
    np.savez_compressed(out, **num, **text)
    return len(rows), k


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--decisions", required=True)
    ap.add_argument("--out", required=True, help=".csv or .npz")
    ap.add_argument("--stages", default="mcts,mctsMix",
                    help="comma-separated stage ids to keep ('' = all with a table)")
    args = ap.parse_args()
    stages = set(s for s in args.stages.split(",") if s) or None
    rows = list(iter_candidate_rows(args.decisions, stages))
    if args.out.endswith(".npz"):
        n, k = write_npz(rows, args.out)
    else:
        n, k = write_csv(rows, args.out)
    by = group_by_decision(rows)
    # Sanity readouts: the visit-best argmax should equal the played row on
    # ~85-95% of decisions (the rest are "search mix" picks).
    rate, flipped, counted = flip_rate(by, lambda r: r["visits"])
    print(f"wrote {n} candidate rows over {len(by)} decisions to {args.out} (K={k})")
    print(f"visit-argmax != played on {flipped}/{counted} = {100 * rate:.1f}% (the search-mix rate)")
    weights = [search_disagreement(v) for v in by.values()]
    if weights:
        print(f"mean search-disagreement weight {sum(weights) / len(weights):.3f}")


if __name__ == "__main__":
    main()
