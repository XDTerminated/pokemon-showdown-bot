# -*- coding: utf-8 -*-
"""Conditional analyses (endgame + lead buckets) for pool and paired runs.

Pool runs (tools/ops/run_ab.py layout: <runDir>/pair<k>/{A,B}/ with bot.log +
decisions.jsonl), pooled across every run dir given:

    python tools/audit/conditionals.py pool local/runs/run-20260818-000624 [more run dirs...]

Paired ladder runs (each instance's own grind log + decisions.jsonl):

    python tools/audit/conditionals.py paired \
        --log-a acctA/out16.txt --decisions-a acctA/decisions.jsonl \
        --log-b acctB/out16.txt --decisions-b acctB/decisions.jsonl \
        [--label-a "A fix28" --label-b "B fix25"] [--no-clip]

Buckets (a game counts once per bucket it ever entered):
  reach<=3   ourAlive + oppAlive <= 3 with every opponent mon revealed
  2v1-ahead  ourAlive == 2, oppAlive == 1, all revealed
  true 1v1   ourAlive == 1, oppAlive == 1, all revealed
  held-lead@0.7  any decision with pwin >= 0.7
  +1-mon@t25     exactly +1 living mon at any turn >= 25

Read docs/internal/longgame-mining-2026-08-18.md before interpreting anything keyed on
game length; raw length buckets carry the forfeit-asymmetry selection effect.
The n=60 pool reads +/-12%: a bucket covering a small game fraction will read
even by construction.
"""
import argparse
import glob
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from session import (outcomes, endgame_buckets, lead_buckets,  # noqa: E402
                     bucket_report, clip_to_overlap)


def merge(into, more):
    for k, v in more.items():
        into.setdefault(k, set()).update(v)


def run_pool(args):
    for side in ("A", "B"):
        results, buckets = {}, {}
        for run in args.run_dirs:
            for home in sorted(glob.glob(os.path.join(run, "pair*", side))):
                dec = os.path.join(home, "decisions.jsonl")
                # Battle ids restart with every local server: qualify by run.
                oo = outcomes(os.path.join(home, "bot.log"))
                results.update({(run, b): won for b, won in oo.items()})
                for found in (endgame_buckets(dec, set(oo)), lead_buckets(dec, set(oo))):
                    merge(buckets, {k: {(run, b) for b in v} for k, v in found.items()})
        bucket_report(side, results, buckets)


def run_paired(args):
    ra, rb = outcomes(args.log_a), outcomes(args.log_b)
    if not args.no_clip:
        # Same window on both sides, as paired.py does for the headline.
        ga = [(i, b, "W" if w else "L") for i, (b, w) in enumerate(ra.items())]
        gb = [(i, b, "W" if w else "L") for i, (b, w) in enumerate(rb.items())]
        ga, gb = clip_to_overlap(ga, gb)
        ra = {b: r == "W" for _, b, r in ga}
        rb = {b: r == "W" for _, b, r in gb}
    for label, results, dec in ((args.label_a, ra, args.decisions_a),
                                (args.label_b, rb, args.decisions_b)):
        buckets = endgame_buckets(dec, set(results))
        buckets.update(lead_buckets(dec, set(results)))
        bucket_report(label, results, buckets)


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)
    p = sub.add_parser("pool", help="A/B harness run dirs (pooled)")
    p.add_argument("run_dirs", nargs="+")
    p.set_defaults(fn=run_pool)
    q = sub.add_parser("paired", help="two ladder instances (own logs + decisions)")
    for side in ("a", "b"):
        q.add_argument(f"--log-{side}", required=True)
        q.add_argument(f"--decisions-{side}", required=True)
        q.add_argument(f"--label-{side}", default=side.upper())
    q.add_argument("--no-clip", action="store_true",
                   help="do not clip both sides to the overlapping battle-id window")
    q.set_defaults(fn=run_paired)
    args = ap.parse_args()
    args.fn(args)


if __name__ == "__main__":
    main()
