# -*- coding: utf-8 -*-
"""Paired-run analysis CLI: the drift-free build comparison.

    python tools/audit/paired.py \
        --log-a acctA/out.txt --cache-a acctA/replays --bot-a ExistingBalance376 \
        --log-b acctB/out.txt --cache-b acctB/replays --bot-b ExistingBalance377

Two binaries, two accounts, same time window; the implied-strength DIFFERENCE
cancels the +/-50-60 Elo ladder environment term. The longer session is
clipped to the shorter's last battle id (globally chronological) so both sides
cover the same real-time window. Protocol requirements (learned the hard way):
2-concurrent per bot (shared per-IP quota is ~12 battle starts / 3 min), both
binaries with the search-retry fix (fix22+), accounts band-matched.
"""
import argparse
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from session import Session, paired_difference, DECISIONS_DEFAULT  # noqa: E402


def main():
    ap = argparse.ArgumentParser()
    for side in ("a", "b"):
        ap.add_argument(f"--log-{side}", required=True)
        ap.add_argument(f"--cache-{side}", required=True)
        ap.add_argument(f"--bot-{side}", required=True)
    ap.add_argument("--decisions", default=DECISIONS_DEFAULT)
    args = ap.parse_args()

    sa = Session(args.log_a, args.cache_a, args.bot_a, args.decisions)
    sb = Session(args.log_b, args.cache_b, args.bot_b, args.decisions)
    print("fetch A:", dict(sa.fetch_replays()))
    print("fetch B:", dict(sb.fetch_replays()))

    diff, sd, z, p, a, b = paired_difference(sa, sb)
    for name, d in (("A", a), ("B", b)):
        print(f"  {name}: n={d[2]} W={d[3]} implied {d[0]:.0f} +/- {d[1]:.0f} "
              f"(oppMean {d[4]:.0f})")
    print(f"\nPAIRED DIFFERENCE (A - B): {diff:+.0f} Elo  "
          f"(sd {sd:.0f}, z={z:+.2f}, p={p:.3f})")


if __name__ == "__main__":
    main()
