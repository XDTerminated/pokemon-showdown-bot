#!/usr/bin/env python3
"""Paired LADDER comparison of two builds, with the accounts swapped halfway.

    python tools/ops/paired_run.py local/bin/new local/bin/old \
        --account-1 NAME1 --account-2 NAME2 --games 400 [--dry-run]

This plays rated games on the public server. Both builds ladder at the same
time, so the time-of-day drift cancels; after half the games the accounts swap
builds, so whatever is specific to an account (its current rating, hence the
opponents it is matched with) cancels too. The verdict is the mean of the two
legs. A large "account effect" line means a run without the swap would have
been misleading. Raw win rates are printed next to the implied strengths: at
similar opponent ratings the two must agree.

Each leg lives in local/runs/<name>/leg<i>/{A,B}/. A side below --stop-wr after
--min-games gets a stop.grind file: it finishes its live games and exits.
Passwords, for registered accounts, are read from the environment variables
PSB_PASSWORD_1 / PSB_PASSWORD_2 and end up only in the git-ignored run folder.
"""
import argparse
import json
import math
import os
import subprocess
import sys
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools" / "audit"))
from session import Session, outcomes, paired_difference  # noqa: E402


def write_config(home, account, password, games, extra, args):
    home.mkdir(parents=True)
    cfg = {"username": account, "password": password, "format": "gen9randombattle",
           "agent": "mcts", "search_time_ms": args.time_ms, "sample_worlds": args.worlds,
           "max_battles": games, "ladder": True, "concurrent_battles": args.concurrent,
           "data_dir": str(ROOT / "data"), "set_timer": True, **extra}
    path = home / "config.json"
    path.touch(mode=0o600)
    path.write_text(json.dumps(cfg, indent=2))


def play(leg, bins, args):
    procs = {s: subprocess.Popen([str(bins[s]), "config.json"], cwd=leg / s,
                                 stdout=open(leg / s / "bot.log", "wb"),
                                 stderr=subprocess.STDOUT, start_new_session=True)
             for s in bins}
    end = time.time() + args.deadline_h * 3600
    seen = {}
    try:
        while any(p.poll() is None for p in procs.values()):
            time.sleep(30)
            for s in procs:
                res = outcomes(str(leg / s / "bot.log"))
                w, n = sum(res.values()), len(res)
                if seen.get(s) != n:
                    seen[s] = n
                    print(f"[{leg.name}] {s}: {w}-{n - w}", flush=True)
                losing = n >= args.min_games and w / n < args.stop_wr
                if (losing or time.time() > end) and not (leg / s / "stop.grind").exists():
                    (leg / s / "stop.grind").touch()
                    print(f"[{leg.name}] {s}: stopping ({'win rate' if losing else 'deadline'})")
    except KeyboardInterrupt:
        for s in procs:
            (leg / s / "stop.grind").touch()
        print("finishing the live games before exiting...", flush=True)
        for p in procs.values():
            p.wait()
        raise


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("a", type=Path)
    ap.add_argument("b", type=Path)
    ap.add_argument("--account-1", required=True)
    ap.add_argument("--account-2", required=True)
    ap.add_argument("--games", type=int, default=400, help="games per build, over both legs")
    ap.add_argument("--name", default=time.strftime("paired-%Y%m%d-%H%M%S"))
    ap.add_argument("--time-ms", type=int, default=6000)
    ap.add_argument("--worlds", type=int, default=8)
    ap.add_argument("--concurrent", type=int, default=2)
    ap.add_argument("--extra-a", type=json.loads, default={})
    ap.add_argument("--extra-b", type=json.loads, default={})
    ap.add_argument("--min-games", type=int, default=120)
    ap.add_argument("--stop-wr", type=float, default=0.40)
    ap.add_argument("--deadline-h", type=float, default=16, help="per leg")
    ap.add_argument("--dry-run", action="store_true", help="write the configs and stop")
    args = ap.parse_args()

    bins = {"A": args.a.resolve(), "B": args.b.resolve()}
    for p in bins.values():
        if not p.is_file():
            sys.exit(f"no such binary: {p}")
    accounts = [(args.account_1, os.environ.get("PSB_PASSWORD_1", "")),
                (args.account_2, os.environ.get("PSB_PASSWORD_2", ""))]
    run = ROOT / "local" / "runs" / args.name
    legs = []
    for i in (1, 2):
        order = accounts if i == 1 else accounts[::-1]
        for side, (acct, pw), extra in zip("AB", order, (args.extra_a, args.extra_b)):
            write_config(run / f"leg{i}" / side, acct, pw, args.games // 2, extra, args)
        legs.append((run / f"leg{i}", order))
    if args.dry_run:
        print(f"configs written under {run.relative_to(ROOT)}")
        return

    lines, diffs, sds, wins, played = [], [], [], {"A": 0, "B": 0}, {"A": 0, "B": 0}
    for leg, order in legs:
        play(leg, bins, args)
        sess = {s: Session(str(leg / s / "bot.log"), str(leg / s / "replays"), order[k][0],
                           str(leg / s / "decisions.jsonl")) for k, s in enumerate("AB")}
        for s in sess.values():
            s.fetch_replays()
        diff, sd, _, _, a, b = paired_difference(sess["A"], sess["B"])
        diffs.append(diff)
        sds.append(sd)
        for s in "AB":
            res = outcomes(str(leg / s / "bot.log"))
            wins[s] += sum(res.values())
            played[s] += len(res)
        lines.append(f"{leg.name}: A {a[0]:.0f}+/-{a[1]:.0f} (opponents {a[4]:.0f}), "
                     f"B {b[0]:.0f}+/-{b[1]:.0f} (opponents {b[4]:.0f}), A-B {diff:+.0f}")
    mean, sd = sum(diffs) / 2, math.hypot(*sds) / 2
    lines += [f"build effect A-B: {mean:+.0f} Elo, 95% CI [{mean - 1.96 * sd:+.0f}, "
              f"{mean + 1.96 * sd:+.0f}]",
              f"account effect:   {(diffs[0] - diffs[1]) / 2:+.0f} Elo (cancelled by the swap)",
              *(f"raw win rate {s}: {wins[s]}/{played[s]} = "
                f"{wins[s] / max(1, played[s]):.1%}" for s in "AB")]
    (run / "summary.txt").write_text("\n".join(lines) + "\n")
    print("\n".join(lines))


if __name__ == "__main__":
    main()
