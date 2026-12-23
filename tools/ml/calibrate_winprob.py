"""Calibrate P(win) from a decisions.jsonl and derive probability-unit thresholds.

Usage:
    python tools/ml/calibrate_winprob.py --decisions decisions.jsonl
        [--out tools/ml/calibration.json] [--test-fraction 0.25] [--seed 7]

Outputs the calibration JSON (coefficients + metrics) and prints a full
report including a paste-ready C++ snippet for src/bot/eval/win_prob.h.
numpy/pandas only (no sklearn): logistic regression is fit by IRLS with a
tiny ridge term. Formerly ml/calibrate.py (which also carried a hardcoded
map of 2026-08 session logs for a one-off eval-health section; that section
is gone — session-level slices belong in tools/audit/).
"""

import argparse
import json
import os
import sys
import tempfile

import numpy as np
import pandas as pd

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))

V_CLIP = 400.0  # search v is clipped to +/-400 before entering the model
RIDGE = 1e-4

# ---------------------------------------------------------------- load data

def hazard_score(h):
    # Fallback for rows logged before the C++ side emitted hazOur/hazOpp
    # (bot::hazardScore): 2*StealthRock + spikes + toxic-spikes + web.
    h = h or {}
    return (2.0 * bool(h.get("sr")) + (h.get("spikes") or 0)
            + (h.get("tspikes") or 0) + bool(h.get("web")))


REQUIRED = ("battle", "turn", "choice", "v", "d", "ourAlive", "oppAlive",
            "hidden", "hazards", "ourTeraUsed")


def load(path):
    decisions, results = [], {}
    dec = json.JSONDecoder()
    bad = 0
    try:
        f = open(path, encoding="utf-8", errors="replace")
    except FileNotFoundError:
        sys.exit(f"error: decisions file not found: {path}")
    with f:
        for line in f:
            line = line.strip()
            pos = 0
            while pos < len(line):
                try:
                    j, end = dec.raw_decode(line, pos)
                except json.JSONDecodeError:
                    bad += 1
                    break
                pos = end
                while pos < len(line) and line[pos] in " \t,":
                    pos += 1
                if not isinstance(j, dict):
                    continue
                if j.get("type") == "result" and "battle" in j and "result" in j:
                    results[j["battle"]] = j["result"]
                elif j.get("type") == "decision":
                    decisions.append(j)
    if bad:
        print(f"[warn] {bad} unparseable line fragments skipped")
    rows = []
    missing = 0
    for i, j in enumerate(decisions):
        if any(k not in j for k in REQUIRED):
            missing += 1  # older schema or a truncated row: skip, don't crash
            continue
        if j["v"] is None or j["d"] is None:
            missing += 1  # schema 2: a shortcut row has no search value
            continue
        j.setdefault("our", {"hp": 0.0})   # forced replacement after a faint
        j.setdefault("opp", {"hp": 100.0})
        haz = j["hazards"] if isinstance(j["hazards"], dict) else {}
        rows.append({
            "order": i,
            "battle": j["battle"],
            "turn": j["turn"],
            "choice": j["choice"],
            "v": j["v"],
            "d": j["d"],
            "ourAlive": j["ourAlive"],
            "oppAlive": j["oppAlive"],
            "ourHp": (j["our"] or {}).get("hp", 0.0),
            "oppHp": (j["opp"] or {}).get("hp", 100.0),
            "hidden": j["hidden"],
            "hazOur": j.get("hazOur", hazard_score(haz.get("our"))),
            "hazOpp": j.get("hazOpp", hazard_score(haz.get("opp"))),
            "teraProposed": j.get("teraProposed"),
            "teraClause": j.get("teraClause"),
            "threatTypical": j.get("threatTypical", -1.0),
            "threatMax": j.get("threatMax", -1.0),
            "ourTeraUsed": j["ourTeraUsed"],
        })
    if missing:
        print(f"[warn] {missing} decision rows lacked a required key and were skipped")
    if not rows:
        sys.exit("error: no usable decision rows found")
    df = pd.DataFrame(rows)
    df["result"] = df["battle"].map(results)
    return df, results


# ------------------------------------------------------- logistic regression

def fit_logistic(X, y, ridge=RIDGE, iters=100):
    """IRLS on standardized features; returns raw-scale (intercept, coefs).
    Returns (nan, nan-vector) for an empty or single-class sample, where the
    normal equations are singular / the MLE does not exist."""
    X = np.asarray(X, float)
    y = np.asarray(y, float)
    k = X.shape[1] if X.ndim == 2 else 0
    if len(y) == 0 or k == 0 or y.min() == y.max():
        print(f"[warn] fit_logistic: degenerate sample (n={len(y)}), returning nan")
        return float("nan"), np.full(k, np.nan)
    mu, sd = X.mean(0), X.std(0)
    sd[sd == 0] = 1.0
    Z = np.column_stack([np.ones(len(X)), (X - mu) / sd])
    w = np.zeros(Z.shape[1])
    for _ in range(iters):
        p = 1.0 / (1.0 + np.exp(-Z @ w))
        W = np.clip(p * (1 - p), 1e-9, None)
        g = Z.T @ (y - p) - ridge * w
        H = (Z * W[:, None]).T @ Z + ridge * np.eye(Z.shape[1])
        try:
            step = np.linalg.solve(H, g)
        except np.linalg.LinAlgError:
            print("[warn] fit_logistic: singular Hessian, using least-squares step")
            step = np.linalg.lstsq(H, g, rcond=None)[0]
        w += step
        if np.max(np.abs(step)) < 1e-10:
            break
    b_std, b0_std = w[1:], w[0]
    coefs = b_std / sd
    intercept = b0_std - float(np.sum(b_std * mu / sd))
    return intercept, coefs


def predict(intercept, coefs, X):
    return 1.0 / (1.0 + np.exp(-(intercept + X @ coefs)))


def auc(y, p):
    ranks = pd.Series(p).rank().to_numpy()  # average ties
    npos, nneg = y.sum(), (1 - y).sum()
    if npos == 0 or nneg == 0:
        return float("nan")
    return (ranks[y == 1].sum() - npos * (npos + 1) / 2) / (npos * nneg)


def logloss(y, p):
    p = np.clip(p, 1e-12, 1 - 1e-12)
    return float(-np.mean(y * np.log(p) + (1 - y) * np.log(1 - p)))


def calibration_table(y, p, bins=10):
    q = pd.qcut(p, bins, duplicates="drop")
    g = pd.DataFrame({"y": y, "p": p, "bin": q}).groupby("bin", observed=True)
    return g.agg(n=("y", "size"), mean_pred=("p", "mean"), win_rate=("y", "mean"))


# ---------------------------------------------------------------- main

def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--decisions", required=True, help="decisions.jsonl to fit on")
    ap.add_argument("--out", default=os.path.join(tempfile.gettempdir(), "calibration.json"),
                    help="where to write the fitted coefficients (default: the system temp "
                         "dir; pass tools/ml/calibration.json explicitly to replace the shipped fit)")
    ap.add_argument("--test-fraction", type=float, default=0.25)
    ap.add_argument("--seed", type=int, default=7)
    args = ap.parse_args()

    df, results = load(args.decisions)

    lab = df[df["result"].isin(["W", "L"])].copy()
    if lab.empty:
        sys.exit("error: no decision rows with a W/L result row for their battle")
    lab["win"] = (lab["result"] == "W").astype(float)
    battles = lab["battle"].unique()
    print(f"decisions: {len(df)}  labeled decisions: {len(lab)}  "
          f"labeled battles: {len(battles)}  "
          f"win rate: {lab.groupby('battle')['win'].first().mean():.3f}")

    # ---------------- features
    lab["vc"] = lab["v"].clip(-V_CLIP, V_CLIP)
    lab["matDiff"] = lab["ourAlive"] - lab["oppAlive"]
    lab["vXturn"] = lab["vc"] * lab["turn"] / 100.0  # scaled for readability
    FEATS = ["vc", "matDiff", "ourHp", "oppHp", "turn", "vXturn",
             "hidden", "hazOur", "hazOpp"]

    rng = np.random.default_rng(args.seed)
    test_battles = set(rng.choice(battles, int(len(battles) * args.test_fraction),
                                  replace=False))
    lab["is_test"] = lab["battle"].isin(test_battles)
    tr, te = lab[~lab["is_test"]], lab[lab["is_test"]]
    print(f"split by battle: train {len(tr)} rows / {len(battles)-len(test_battles)} battles, "
          f"test {len(te)} rows / {len(test_battles)} battles")

    Xtr, ytr = tr[FEATS].to_numpy(float), tr["win"].to_numpy()
    Xte, yte = te[FEATS].to_numpy(float), te["win"].to_numpy()

    b0, coefs = fit_logistic(Xtr, ytr)
    p_tr, p_te = predict(b0, coefs, Xtr), predict(b0, coefs, Xte)

    # baseline: logistic on raw (clipped) v alone
    vb0, vcoef = fit_logistic(Xtr[:, :1], ytr)
    pv_te = predict(vb0, vcoef, Xte[:, :1])

    print("\n=== MODEL (train->test, split by battle) ===")
    print(f"full model : AUC {auc(yte, p_te):.4f}  logloss {logloss(yte, p_te):.4f}"
          f"   (train AUC {auc(ytr, p_tr):.4f})")
    print(f"raw-v base : AUC {auc(yte, pv_te):.4f}  logloss {logloss(yte, pv_te):.4f}"
          f"   (v coef {vcoef[0]:.5f}, b0 {vb0:.3f})")
    print("\ncoefficients (raw units):")
    for f, c in zip(FEATS, coefs):
        print(f"  {f:9s} {c:+.6f}")
    print(f"  intercept {b0:+.6f}")

    print("\ncalibration curve (test, full model):")
    print(calibration_table(yte, p_te).to_string(float_format=lambda x: f"{x:.3f}"))
    print("\ncalibration curve (test, raw-v baseline):")
    print(calibration_table(yte, pv_te).to_string(float_format=lambda x: f"{x:.3f}"))

    # refit on ALL labeled data for the exported formula
    Xall, yall = lab[FEATS].to_numpy(float), lab["win"].to_numpy()
    B0, C = fit_logistic(Xall, yall)
    lab["pwin"] = predict(B0, C, Xall)

    # ---------------- threshold derivations (probability units)
    logit = lambda p: float(np.log(p / (1 - p)))  # noqa: E731
    med_turn = float(lab["turn"].median())
    # effective d(logit)/d(v) at the median turn (v and v*turn/100 terms)
    dv = C[FEATS.index("vc")] + C[FEATS.index("vXturn")] * med_turn / 100.0

    print("\n=== THRESHOLDS ===")
    # --- tera gate (historically: block when search delta d < -60)
    prop = lab[lab["teraProposed"] == True]  # noqa: E712
    gate_blocked = lab[lab["teraClause"] == "gate"]
    print(f"\n[tera gate]  teraProposed lines: {len(prop)}")
    if len(prop):
        for cut in (0.10, 0.15, 0.20):
            frac = float((prop["pwin"] < cut).mean())
            print(f"  P(win)<{cut:.2f} would block {frac*100:5.1f}% of proposed teras")
        q15 = float(prop["pwin"].quantile(0.15))
        print(f"  cutoff that blocks exactly 15% of proposed teras: P<{q15:.3f}")
    if len(gate_blocked):
        print(f"  gate-blocked lines (teraClause=gate, n={len(gate_blocked)}): "
              f"median P(win) {gate_blocked['pwin'].median():.3f}, "
              f"IQR [{gate_blocked['pwin'].quantile(.25):.3f}, "
              f"{gate_blocked['pwin'].quantile(.75):.3f}]")
    zc = logit(0.15)
    print(f"  v/material equivalent of P<0.15 (logit={zc:.3f}), other feats at their "
          f"means, matDiff free:")
    means = lab[FEATS].mean()
    base = B0 + sum(C[i] * means[f] for i, f in enumerate(FEATS)
                    if f not in ("vc", "vXturn", "matDiff"))
    for md in (-2, -1, 0, 1):
        vcut = (zc - base - C[FEATS.index("matDiff")] * md) / dv if dv else float("nan")
        print(f"    matDiff={md:+d}: block tera when v < {vcut:7.1f}")

    # --- eval-point -> probability conversions (sack, churn)
    for name, pts in (("sack trigger  (sweepPenalty>80)", 80.0),
                      ("churn margin  (clearEdge>40)", 40.0)):
        dl = dv * pts
        dp50 = 1 / (1 + np.exp(-dl)) - 0.5
        print(f"\n[{name}]  {pts:.0f} eval pts = {dl:.3f} logits "
              f"= {dp50*100:.1f} pp of win prob at P=0.5")

    # ---------------- sanity: tera clause histogram (instrumented lines)
    print("\n=== TERA CLAUSES (instrumented lines) ===")
    inst = df[df["teraClause"].notna()].copy()
    if inst.empty:
        print("  (no teraClause-instrumented rows)")
    else:
        inst["spent"] = inst["choice"].astype(str).str.contains("terastallize")
        ct = (inst[inst["teraClause"] != ""]
              .groupby(["teraClause", "spent"]).size().unstack(fill_value=0))
        print(ct.to_string())
        sup = inst[(inst["teraClause"] != "") & (~inst["spent"])]
        print("suppression share:",
              (sup["teraClause"].value_counts(normalize=True) * 100)
              .round(1).to_dict())
        spent_battles = inst[inst["spent"]]["battle"].nunique()
        print(f"battles with a tera spend: {spent_battles} / {inst['battle'].nunique()}")

    # ---------------- sanity: threat blend vs death-on-arrival
    print("\n=== SWITCH THREAT BLEND vs DEATH-ON-ARRIVAL ===")
    thr = df[df["threatTypical"] >= 0].sort_values(["battle", "order"])
    recs = []
    for bid, g in thr.groupby("battle"):
        gall = df[df["battle"] == bid].sort_values("order")
        for _, row in g.iterrows():
            nxt = gall[gall["order"] > row["order"]]
            if nxt.empty:
                continue  # censored: battle ended
            n0 = nxt.iloc[0]
            if n0["turn"] > row["turn"] + 1:
                continue  # gap (shouldn't happen much) -> censor
            died = float(n0["ourAlive"] < row["ourAlive"])
            recs.append((row["threatTypical"], row["threatMax"], died))
    tb = pd.DataFrame(recs, columns=["typ", "mx", "died"])
    if tb.empty or tb["died"].nunique() < 2:
        print(f"  labeled switch-ins: {len(tb)} (too few / single-class; skipped)")
    else:
        print(f"labeled switch-ins: {len(tb)}, death-on-arrival rate {tb['died'].mean():.3f}")
        best = (None, -1)
        for w in np.arange(0, 1.0001, 0.05):
            s = w * tb["typ"] + (1 - w) * tb["mx"]
            a = auc(tb["died"].to_numpy(), s.to_numpy())
            if a > best[1]:
                best = (w, a)
        print(f"best blend: w_typical={best[0]:.2f} / w_max={1-best[0]:.2f}  "
              f"AUC={best[1]:.3f}")
        for w in (0.0, 0.25, 0.5, 0.75, 1.0):
            s = w * tb["typ"] + (1 - w) * tb["mx"]
            print(f"  w_typ={w:.2f}: AUC={auc(tb['died'].to_numpy(), s.to_numpy()):.3f}")
        ib, ic = fit_logistic(tb[["typ", "mx"]].to_numpy(float), tb["died"].to_numpy())
        denom = ic[0] + ic[1]
        implied = ic[0] / denom if denom else float("nan")
        print(f"logistic coefs: typical {ic[0]:+.5f}, max {ic[1]:+.5f} "
              f"-> implied w_typical = {implied:.2f}")

    # ---------------- export
    out = {
        "fitted_on": {"decisions": int(len(lab)), "battles": int(len(battles)),
                      "data": os.path.basename(args.decisions)},
        "test_metrics": {"auc": round(float(auc(yte, p_te)), 4),
                         "logloss": round(float(logloss(yte, p_te)), 4),
                         "baseline_v_auc": round(float(auc(yte, pv_te)), 4),
                         "baseline_v_logloss": round(float(logloss(yte, pv_te)), 4)},
        "v_clip": V_CLIP,
        "features": FEATS,
        "intercept": B0,
        "coefficients": {f: float(c) for f, c in zip(FEATS, C)},
        "notes": "vc=clip(v,-400,400); matDiff=ourAlive-oppAlive; hp in 0-100; "
                 "vXturn=vc*turn/100; haz=2*sr+spikes+tspikes+web",
    }
    with open(args.out, "w", encoding="utf-8") as f:
        json.dump(out, f, indent=2)
    print(f"\nwrote {args.out}")

    # ---------------- C++ snippet
    idx = {f: i for i, f in enumerate(FEATS)}
    print("\n=== C++ SNIPPET ===")
    print(f"""
// P(win) calibration fitted on {len(lab)} decisions / {len(battles)} battles
// (tools/ml/calibrate_winprob.py, {pd.Timestamp.now():%Y-%m-%d}). Test AUC {auc(yte, p_te):.3f}.
// hazOur/hazOpp = 2*stealthRock + spikesLayers + toxicSpikesLayers + web.
inline double winProbability(double v, int ourAlive, int oppAlive,
                             double ourHpPct, double oppHpPct, int turn,
                             int hiddenCount, double hazOur, double hazOpp) {{
    const double vc = std::clamp(v, -{V_CLIP:.1f}, {V_CLIP:.1f});
    const double z = {B0:+.6f}
        {C[idx['vc']]:+.6f} * vc
        {C[idx['matDiff']]:+.6f} * (ourAlive - oppAlive)
        {C[idx['ourHp']]:+.6f} * ourHpPct
        {C[idx['oppHp']]:+.6f} * oppHpPct
        {C[idx['turn']]:+.6f} * turn
        {C[idx['vXturn']]:+.6f} * (vc * turn / 100.0)
        {C[idx['hidden']]:+.6f} * hiddenCount
        {C[idx['hazOur']]:+.6f} * hazOur
        {C[idx['hazOpp']]:+.6f} * hazOpp;
    return 1.0 / (1.0 + std::exp(-z));
}}""")


if __name__ == "__main__":
    main()
