# -*- coding: utf-8 -*-
"""Standard session audit CLI.

    python tools/audit/audit.py --log <grind-out.txt> --cache <replay-dir>
        --bot <account name> [--decisions decisions.jsonl]

Prints: record, implied strength (with the environment-term caveat), blown
leads, loss taxonomy, WR by game length. Pass the decisions.jsonl of the bot
instance that played the log (each instance writes its own, in its cwd).
"""
import argparse
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from session import Session, DECISIONS_DEFAULT  # noqa: E402


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--log", required=True)
    ap.add_argument("--cache", required=True)
    ap.add_argument("--bot", required=True, help="the account that played the log")
    ap.add_argument("--decisions", default=DECISIONS_DEFAULT,
                    help="that instance's decisions.jsonl (default: ./decisions.jsonl)")
    args = ap.parse_args()

    s = Session(args.log, args.cache, args.bot, args.decisions)
    gs = s.games()
    w = sum(1 for _, _, r in gs if r == "W")
    print(f"games {len(gs)}  record {w}-{len(gs) - w} ({w / max(1, len(gs)):.3f})")

    print("fetching replays:", dict(s.fetch_replays()))
    elo, se, n, wins, opp_mean = s.implied_strength()
    print(f"implied strength {elo:.0f} +/- {se:.0f}  (n={n}, oppMean {opp_mean:.0f})")
    print("  CAVEAT: sessions carry a +/-50-60 Elo environment term; never")
    print("  compare builds across sessions - use tools/audit/paired.py.")

    print("\nblown leads:")
    for thr, (blown, reached) in s.blown_leads().items():
        print(f"  pwin>={thr}: {blown}/{reached} = {blown / max(1, reached):.3f}")

    print("\nloss taxonomy:")
    for k, v in s.loss_taxonomy().most_common():
        print(f"  {k:<15} {v}")

    by = s.decisions()
    length = {b: (by[b][-1]["turn"] if by.get(b) else 0) for _, b, _ in gs}
    print("\nWR by length (last logged turn; 0 = no decision rows for the game,")
    print("  i.e. a different instance's decisions.jsonl or a log/decisions mismatch):")
    for lo, hi in ((0, 0), (1, 14), (15, 24), (25, 34), (35, 999)):
        sub = [(b, r) for _, b, r in gs if lo <= length[b] <= hi]
        sw = sum(1 for _, r in sub if r == "W")
        tag = "no rows" if hi == 0 else f"{lo}-{hi}"
        print(f"  {tag:>7}: {sw}/{len(sub)} = {sw / max(1, len(sub)):.3f}")
    print("  (raw length buckets carry the forfeit-asymmetry selection effect;")
    print("   see docs/internal/longgame-mining-2026-08-18.md before reading them)")


if __name__ == "__main__":
    main()
