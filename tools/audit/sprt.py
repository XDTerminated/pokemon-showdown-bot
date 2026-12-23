# -*- coding: utf-8 -*-
"""Sequential probability ratio test (Wald SPRT) on a W/L record.

The pool gauntlet and the paired ladder runs both used a FIXED sample size
(60 / ~400 per side) and read the record at the end. An SPRT lets a run stop
early when the record is already decisive either way, at a pre-registered
error rate, without the "peek and stop on a spike" bias of ad-hoc early
stopping (fix10 postmortem): the boundaries are computed from alpha/beta
BEFORE the run and the verdict is a pure function of (W, L).

Hypotheses are win rates: H0 the candidate wins p0 of decided games (default
0.5, "no better"), H1 it wins p1 (default the win rate of a +35 Elo gain,
0.55). --elo0/--elo1 give them in Elo instead. The log-likelihood ratio

    LLR = W * ln(p1/p0) + L * ln((1-p1)/(1-p0))

accepts H1 at LLR >= ln((1-beta)/alpha) and H0 at LLR <= ln(beta/(1-alpha));
anything between is "continue". Ties are not decided games.

    python tools/audit/sprt.py --wins 38 --losses 22
    python tools/audit/sprt.py --log local/runs/run-.../pair0/A/bot.log --elo1 35
    python tools/audit/sprt.py --wins 20 --losses 40 --alpha 0.05 --beta 0.10

Exit code: 0 continue, 1 accept H0, 2 accept H1 (so a shell wrapper can stop
a run on `exit != 0`). The verdict line always starts with "SPRT:" and ends
with one of the three words `continue`, `H0`, `H1`.

Library use: sprt(wins, losses, p0, p1, alpha, beta) -> SprtResult.
"""
import argparse
import math
import os
import sys
from dataclasses import dataclass

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))


def elo_to_winrate(elo):
    """Expected score of a player `elo` points above its opponent."""
    return 1.0 / (1.0 + 10 ** (-elo / 400.0))


@dataclass
class SprtResult:
    wins: int
    losses: int
    p0: float
    p1: float
    alpha: float
    beta: float
    llr: float
    lower: float  # accept H0 at llr <= lower
    upper: float  # accept H1 at llr >= upper
    verdict: str  # "continue" / "H0" / "H1"

    def line(self):
        n = self.wins + self.losses
        return (f"SPRT: {self.wins}-{self.losses} (n={n}) p0={self.p0:.3f} p1={self.p1:.3f} "
                f"alpha={self.alpha} beta={self.beta} llr={self.llr:+.3f} "
                f"bounds [{self.lower:+.3f}, {self.upper:+.3f}] -> {self.verdict}")


def sprt(wins, losses, p0=0.5, p1=None, alpha=0.05, beta=0.05):
    """Wald SPRT on a binomial W/L record. p1 defaults to the win rate of a
    +35 Elo edge (~0.55). Raises ValueError on a degenerate setup."""
    if p1 is None:
        p1 = elo_to_winrate(35.0)
    if not (0 < p0 < 1 and 0 < p1 < 1) or p0 == p1:
        raise ValueError(f"need 0 < p0 != p1 < 1 (got p0={p0}, p1={p1})")
    if not (0 < alpha < 1 and 0 < beta < 1):
        raise ValueError("alpha and beta must be in (0, 1)")
    if wins < 0 or losses < 0:
        raise ValueError("wins/losses must be non-negative")
    llr = wins * math.log(p1 / p0) + losses * math.log((1 - p1) / (1 - p0))
    upper = math.log((1 - beta) / alpha)
    lower = math.log(beta / (1 - alpha))
    if llr >= upper:
        verdict = "H1"
    elif llr <= lower:
        verdict = "H0"
    else:
        verdict = "continue"
    return SprtResult(wins, losses, p0, p1, alpha, beta, llr, lower, upper, verdict)


def expected_games(p0, p1, alpha, beta, true_p):
    """Wald's approximation of the expected number of decided games before a
    boundary is hit when the true win rate is `true_p` (for planning only)."""
    a = math.log((1 - beta) / alpha)
    b = math.log(beta / (1 - alpha))
    # Per-game expected LLR increment under true_p.
    mu = true_p * math.log(p1 / p0) + (1 - true_p) * math.log((1 - p1) / (1 - p0))
    if abs(mu) < 1e-12:
        return float("inf")
    # Probability of accepting H1 under true_p: exact (up to boundary
    # overshoot) at the two hypotheses; elsewhere a linear interpolation is
    # good enough for planning.
    if abs(true_p - p1) < 1e-12:
        p_h1 = 1 - beta
    elif abs(true_p - p0) < 1e-12:
        p_h1 = alpha
    else:
        t = (true_p - p0) / (p1 - p0)
        p_h1 = min(1.0, max(0.0, alpha + t * (1 - beta - alpha)))
    return (p_h1 * a + (1 - p_h1) * b) / mu


def record_from_log(path):
    """(wins, losses) counted from a grind / A/B bot log ([battle] WON/LOST)."""
    from session import outcomes  # noqa: E402  (same directory)
    res = outcomes(path)
    wins = sum(1 for w in res.values() if w)
    return wins, len(res) - wins


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    src = ap.add_mutually_exclusive_group(required=True)
    src.add_argument("--log", help="bot stdout log to count [battle] WON/LOST from")
    src.add_argument("--wins", type=int)
    ap.add_argument("--losses", type=int, default=None)
    ap.add_argument("--p0", type=float, default=0.5)
    ap.add_argument("--p1", type=float, default=None)
    ap.add_argument("--elo0", type=float, default=None, help="H0 as an Elo edge")
    ap.add_argument("--elo1", type=float, default=None, help="H1 as an Elo edge (default +35)")
    ap.add_argument("--alpha", type=float, default=0.05)
    ap.add_argument("--beta", type=float, default=0.05)
    ap.add_argument("--plan", action="store_true",
                    help="also print the expected decided-game counts under H0/H1")
    args = ap.parse_args(argv)

    if args.log:
        wins, losses = record_from_log(args.log)
    else:
        if args.losses is None:
            ap.error("--losses is required with --wins")
        wins, losses = args.wins, args.losses
    p0 = elo_to_winrate(args.elo0) if args.elo0 is not None else args.p0
    p1 = elo_to_winrate(args.elo1) if args.elo1 is not None else args.p1
    r = sprt(wins, losses, p0, p1, args.alpha, args.beta)
    print(r.line())
    if args.plan:
        for label, tp in (("H0", r.p0), ("H1", r.p1)):
            print(f"  expected decided games under {label} (p={tp:.3f}): "
                  f"{expected_games(r.p0, r.p1, r.alpha, r.beta, tp):.0f}")
    return {"continue": 0, "H0": 1, "H1": 2}[r.verdict]


if __name__ == "__main__":
    sys.exit(main())
