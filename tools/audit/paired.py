# -*- coding: utf-8 -*-
"""Paired-run analysis CLI: the drift-free build comparison.

    python tools/audit/paired.py \
        --log-a acctA/out.txt --cache-a acctA/replays --bot-a ExistingBalance376 \
        --log-b acctB/out.txt --cache-b acctB/replays --bot-b ExistingBalance377 \
        [--decisions-a acctA/decisions.jsonl --decisions-b acctB/decisions.jsonl]

Two binaries, two accounts, same time window; the implied-strength DIFFERENCE
cancels the +/-50-60 Elo ladder environment term. Both sides are clipped to
the overlapping battle-id window (ids are globally chronological) so they
cover the same real time. Protocol requirements (learned the hard way):
2-concurrent per bot (shared per-IP quota is ~12 battle starts / 3 min), both
binaries with the search-retry fix (fix22+), accounts band-matched.

With --decisions-a/-b (each instance's OWN decisions.jsonl, from its working
directory) the endgame conditionals (reach<=3, 2v1-ahead, true 1v1) are
printed per side as well, over the same clipped game set.
"""
import argparse
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from session import (Session, paired_difference, clip_to_overlap,  # noqa: E402
                     endgame_buckets, bucket_report)


def main():
    ap = argparse.ArgumentParser()
    for side in ("a", "b"):
        ap.add_argument(f"--log-{side}", required=True)
        ap.add_argument(f"--cache-{side}", required=True)
        ap.add_argument(f"--bot-{side}", required=True)
        ap.add_argument(f"--decisions-{side}", default=None,
                        help="that instance's decisions.jsonl (enables the "
                             "endgame conditionals)")
    args = ap.parse_args()

    sa = Session(args.log_a, args.cache_a, args.bot_a, args.decisions_a or "")
    sb = Session(args.log_b, args.cache_b, args.bot_b, args.decisions_b or "")
    print("fetch A:", dict(sa.fetch_replays()))
    print("fetch B:", dict(sb.fetch_replays()))

    diff, sd, z, p, a, b = paired_difference(sa, sb)
    for name, d in (("A", a), ("B", b)):
        print(f"  {name}: n={d[2]} W={d[3]} implied {d[0]:.0f} +/- {d[1]:.0f} "
              f"(oppMean {d[4]:.0f})")
    print(f"\nPAIRED DIFFERENCE (A - B): {diff:+.0f} Elo  "
          f"(sd {sd:.0f}, z={z:+.2f}, p={p:.3f})")

    if args.decisions_a and args.decisions_b:
        ga, gb = clip_to_overlap(sa.games(), sb.games())
        print("\nendgame conditionals (clipped window):")
        for label, games, path in (("A", ga, args.decisions_a),
                                   ("B", gb, args.decisions_b)):
            results = {bid: res == "W" for _, bid, res in games}
            bucket_report(label, results, endgame_buckets(path, set(results)))


if __name__ == "__main__":
    main()
