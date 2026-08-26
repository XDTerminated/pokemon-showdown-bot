# -*- coding: utf-8 -*-
"""Search-value distillation trainer (the leaf_net pipeline).

    python tools/ml/distill_leaf.py --decisions decisions.jsonl \
        --data-dir data --out leaf_model.npz

Trains a 42-feature MLP to predict the root MCTS value from observable
position features PLUS evaluate(s) itself (the 42nd feature) - a residual
correction on the hand eval, not a replacement. Grouped 80/20 split by battle.

STATUS: the lane is CLOSED by measurement (2026-08-09) - held-out residual sd
60 vs the raw eval's 93 did NOT translate to playing strength (56-64 over two
pool legs; throughput exonerated). Kept because the pipeline is the template
for any future eval-side attempt, whose bar is bench-structure features plus a
DECISION-FLIP offline metric, not value fidelity. See memory
leaf-distillation-null and CLAUDE.md.

Feature order here must stay in exact lockstep with src/bot/eval/leaf_eval.cpp;
the exporter emits reference vectors that agent-test pins the C++ forward
pass against.
"""
import argparse
import hashlib
import io
import json
import math
import os
import re
import sys

import numpy as np

WEATHERS = ["RainDance", "SunnyDay", "Sandstorm", "Snow"]
TERRAINS = ["electricterrain", "grassyterrain", "psychicterrain", "mistyterrain"]


def tid(s):
    return re.sub(r"[^a-z0-9]", "", (s or "").lower())


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--decisions", required=True)
    ap.add_argument("--data-dir", required=True)
    ap.add_argument("--out", required=True)
    ap.add_argument("--epochs", type=int, default=60)
    args = ap.parse_args()

    for needed in (os.path.join(args.data_dir, "pokedex.json"),
                   os.path.join(args.data_dir, "typechart.json"),
                   args.decisions):
        if not os.path.exists(needed):
            sys.exit(f"error: input file not found: {needed}")
    pd = json.load(io.open(os.path.join(args.data_dir, "pokedex.json"),
                           encoding="utf-8"))
    tc = json.load(io.open(os.path.join(args.data_dir, "typechart.json"),
                           encoding="utf-8"))
    pdi = {tid(k): v for k, v in pd.items()}

    def species_feats(name):
        e = pdi.get(tid(name))
        if not e:
            return None
        bs = e.get("baseStats", {})
        return ([bs.get(k, 80) / 180.0
                 for k in ("hp", "atk", "def", "spa", "spd", "spe")],
                e.get("types", ["Normal"]))

    def eff(atypes, dtypes):
        best = 0.0
        for a in atypes:
            m = 1.0
            for d in dtypes:
                m *= tc.get(a, {}).get(d, 1.0)
            best = max(best, m)
        return best

    def haz(h):
        return (2 * (1 if h.get("sr") else 0) + h.get("spikes", 0)
                + h.get("tspikes", 0) + (1 if h.get("web") else 0)) / 5.0

    def boosts_pm(b):
        up = sum(max(0, v) for v in b.values())
        dn = sum(max(0, -v) for v in b.values())
        return up / 6.0, dn / 6.0

    X, y, grp = [], [], []
    with io.open(args.decisions, encoding="utf-8") as f:
        for line in f:
            line = line.strip()
            if not line:
                continue
            try:
                r = json.loads(line)
            except Exception:
                continue
            if r.get("type") != "decision":
                continue
            # Search-valued rows only. The tag is "search", "search mix"
            # (fix28 equilibrium-mix pick) or "endgame solve" (fix23+ solver),
            # each followed by " v=" or " switch v="; the shortcut rows
            # (guaranteed KO, sack, priority finisher, ...) carry no root
            # search value and are skipped.
            reason = r.get("reason", "")
            if not reason.startswith(("search v=", "search switch",
                                      "search mix v=", "search mix switch",
                                      "endgame solve v=", "endgame solve switch")):
                continue
            v, d = r.get("v"), r.get("d")
            if v is None or d is None:
                continue
            our, opp = r.get("our", {}), r.get("opp", {})
            sf_our = species_feats(our.get("species", ""))
            sf_opp = species_feats(opp.get("species", ""))
            if not sf_our or not sf_opp:
                continue
            (bs_o, ty_o), (bs_p, ty_p) = sf_our, sf_opp
            bu_o, bd_o = boosts_pm(our.get("boosts", {}))
            bu_p, bd_p = boosts_pm(opp.get("boosts", {}))
            hz = r.get("hazards", {})
            feats = [
                our.get("hp", 100) / 100.0, opp.get("hp", 100) / 100.0,
                1.0 if our.get("status") else 0.0,
                1.0 if opp.get("status") else 0.0,
                1.0 if our.get("tera") else 0.0,
                1.0 if opp.get("tera") else 0.0,
                bu_o, bd_o, bu_p, bd_p,
                r.get("ourAlive", 6) / 6.0, r.get("oppAlive", 6) / 6.0,
                (r.get("ourAlive", 6) - r.get("oppAlive", 6)) / 6.0,
                r.get("hidden", 0) / 6.0,
                haz(hz.get("our", {})), haz(hz.get("opp", {})),
                min(r.get("turn", 0), 40) / 40.0,
                1.0 if r.get("ourTeraUsed") else 0.0,
                1.0 if r.get("oppTeraUsed") else 0.0,
                eff(ty_o, ty_p) / 4.0, eff(ty_p, ty_o) / 4.0,
            ] + bs_o + bs_p
            for w in WEATHERS:
                feats.append(1.0 if r.get("weather") == w else 0.0)
            for t in TERRAINS:
                feats.append(1.0 if r.get("terrain") == t else 0.0)
            feats.append(max(-600.0, min(600.0, float(v) - float(d))) / 200.0)
            X.append(feats)
            y.append(max(-600.0, min(600.0, float(v))) / 200.0)
            grp.append(r.get("battle", ""))

    X = np.array(X)
    y = np.array(y)
    print(f"rows {len(X)}  feats {X.shape[1]}")
    gh = np.array([int(hashlib.md5(g.encode()).hexdigest()[:8], 16) % 10
                   for g in grp])
    tr = gh < 8
    Xtr, ytr, Xte, yte = X[tr], y[tr], X[~tr], y[~tr]

    rng = np.random.default_rng(7)

    def init(nin, nout):
        return rng.normal(0, math.sqrt(2.0 / nin), (nin, nout)), np.zeros(nout)

    W1, b1 = init(X.shape[1], 64)
    W2, b2 = init(64, 64)
    W3, b3 = init(64, 1)
    params = [W1, b1, W2, b2, W3, b3]
    m = [np.zeros_like(p) for p in params]
    vv = [np.zeros_like(p) for p in params]
    lr, beta1, beta2, epsl = 1e-3, 0.9, 0.999, 1e-8

    def forward(Xb):
        h1 = np.maximum(0, Xb @ W1 + b1)
        h2 = np.maximum(0, h1 @ W2 + b2)
        return h1, h2, (h2 @ W3 + b3).ravel()

    val_cut = len(Xte) // 2
    Xval, yval = Xte[:val_cut], yte[:val_cut]
    Xho, yho = Xte[val_cut:], yte[val_cut:]
    best = (1e9, None)
    t = 0
    idx = np.arange(len(Xtr))
    for _ in range(args.epochs):
        rng.shuffle(idx)
        for i in range(0, len(idx), 512):
            b = idx[i:i + 512]
            Xb, yb = Xtr[b], ytr[b]
            h1, h2, out = forward(Xb)
            g = 2 * (out - yb) / len(b)
            gW3 = h2.T @ g[:, None]
            gb3 = g.sum(keepdims=True)
            gh2 = np.outer(g, W3.ravel()) * (h2 > 0)
            gW2 = h1.T @ gh2
            gb2 = gh2.sum(0)
            gh1 = gh2 @ W2.T * (h1 > 0)
            gW1 = Xb.T @ gh1
            gb1 = gh1.sum(0)
            grads = [gW1, gb1, gW2, gb2, gW3, gb3.ravel()]
            t += 1
            for j, (p, gr) in enumerate(zip(params, grads)):
                m[j] = beta1 * m[j] + (1 - beta1) * gr
                vv[j] = beta2 * vv[j] + (1 - beta2) * gr * gr
                p -= lr * (m[j] / (1 - beta1 ** t)) / \
                    (np.sqrt(vv[j] / (1 - beta2 ** t)) + epsl)
        _, _, pv = forward(Xval)
        mse = float(np.mean((pv - yval) ** 2))
        if mse < best[0]:
            best = (mse, [p.copy() for p in params])
    if best[1]:
        W1, b1, W2, b2, W3, b3 = best[1]
    _, _, ph = forward(Xho)
    r2 = 1 - float(np.mean((ph - yho) ** 2)) / float(np.var(yho))
    print(f"held-out R^2 {r2:.4f}  residual sd "
          f"{float(np.std(ph - yho)) * 200:.0f} eval pts")
    ref_idx = np.arange(5)
    _, _, ref_out = forward(Xho[ref_idx])
    np.savez(args.out, W1=W1, b1=b1, W2=W2, b2=b2, W3=W3, b3=b3,
             ref_in=Xho[ref_idx], ref_out=ref_out)
    print(f"saved {args.out}")


if __name__ == "__main__":
    main()
