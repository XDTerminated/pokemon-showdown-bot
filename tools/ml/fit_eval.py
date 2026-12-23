#!/usr/bin/env python3
"""Fit the learned position score (gate_learned_eval) to finished self-play games.

    build/fast/selfplay --data data --games 8000 --iterations 1000 --worlds 4 \\
        --gates-a LIST --gates-b LIST --dump-eval build/eval.bin
    .venv/bin/python tools/ml/fit_eval.py build/eval.bin

Logistic regression on (our feature - their feature) with no intercept, so the
score is the same from either side. Games are split, never positions, for the
held-out check. Writes src/bot/search/learned_eval_weights.h unless --dry-run.
"""
import argparse
import re
from pathlib import Path

import numpy as np

SRC = Path(__file__).resolve().parents[2] / "src" / "bot" / "search"
LEAF_SIGMOID = 0.0125  # EvalScale::kLeafSigmoid


def fit(x, y, w, l2):
    """Newton's method on weighted, standardised features."""
    sd = np.sqrt((w[:, None] * x * x).sum(0) / w.sum()) + 1e-9
    z, b = x / sd, np.zeros(x.shape[1])
    for _ in range(30):
        p = 1 / (1 + np.exp(-z @ b))
        g = z.T @ (w * (p - y)) + l2 * b
        h = (z * (w * p * (1 - p))[:, None]).T @ z + l2 * np.eye(len(b))
        step = np.linalg.solve(h, g)
        b -= step
        if abs(step).max() < 1e-7:
            break
    return b / sd


def loss(p, y, w):
    p = np.clip(p, 1e-4, 1 - 1e-4)
    return -(w * (y * np.log(p) + (1 - y) * np.log(1 - p))).sum() / w.sum()


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("data", type=Path, nargs="+")
    ap.add_argument("--l2", type=float, default=2.0)
    ap.add_argument("--plan", action="store_true", help="fit both feature sets, for gate_plan_eval")
    ap.add_argument("--dry-run", action="store_true")
    a = ap.parse_args()
    header = (SRC / "learned_eval.h").read_text()
    listed = lambda key: re.findall(r'"(\w+)"', header[header.index(key):header.index("};", header.index(key))])
    names, plan = listed("kEvalFeatureNames"), listed("kPlanFeatureNames")
    width = len(names) + len(plan)
    if a.plan:
        names += plan
    parts = []
    for i, f in enumerate(a.data):
        r = np.fromfile(f, np.float32).reshape(-1, width + 2)[:, :len(names) + 2].astype(np.float64)
        r[:, 0] += i * 1e7  # game ids stay distinct across files
        parts.append(r)
    r = np.concatenate(parts)
    ids, inverse, counts = np.unique(r[:, 0], return_inverse=True, return_counts=True)
    w = 1 / np.sqrt(counts[inverse])  # a long game is not many times the evidence
    y, x = r[:, 1], r[:, 2:]
    test = inverse % 5 == 0
    b = fit(x[~test], y[~test], w[~test], a.l2)
    p = 1 / (1 + np.exp(-x @ b))
    base = np.zeros(len(names))
    base[names.index("alive")], base[names.index("hp")], base[names.index("item")] = 0.375, 1.25, 0.125
    q = 1 / (1 + np.exp(-x @ base))
    print(f"{len(ids)} games, {len(r)} positions; held-out loss: fitted {loss(p[test], y[test], w[test]):.4f}, "
          f"material+HP by hand {loss(q[test], y[test], w[test]):.4f}, coin flip 0.6931")
    b = fit(x, y, w, a.l2) / LEAF_SIGMOID
    for n, v, used in zip(names, b, (x != 0).mean(0)):
        print(f"  {n:15}{v:9.1f}   nonzero in {used:.1%}")
    if not a.dry_run:
        rows = "".join(f"    {v:.4f},  // {n}\n" for n, v in zip(names, b))
        (SRC / ("plan_eval_weights.h" if a.plan else "learned_eval_weights.h")).write_text(
            "#pragma once\n// Written by tools/ml/fit_eval.py; do not edit by hand.\n#include <array>\n"
            f"namespace bot::search {{\ninline constexpr std::array<double, {len(names)}> {"kPlanWeights" if a.plan else "kLearnedWeights"} = {{\n{rows}}};\n"
            "}  // namespace bot::search\n")


if __name__ == "__main__":
    main()
