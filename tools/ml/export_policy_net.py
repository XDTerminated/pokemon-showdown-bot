# -*- coding: utf-8 -*-
"""im2 policy-net exporter: policy_model.npz + policy_tables.json ->
src/bot/eval/policy_net.h in the exact shipped format.

    python tools/ml/export_policy_net.py --model policy_model.npz \
        --tables policy_tables.json --features policy_feats.jsonl \
        --out policy_net_new.h

Emits the same constant names/shapes the C++ inference reads (policyScoreNet
and the priorLookup tables in bot::pn), plus regenerated parity vectors:
kTestInputs = the first 5 candidate rows of the first HELD-OUT decision with
>= 5 candidates, kTestOutputs = their scores computed with the ROUNDED
constants exactly as the C++ will (standardize, relu MLP, sigmoid, clipped
logit) — policy-prior-test pins the C++ forward pass against them at 1e-6.

All floats are printed with %.9g (the shipped header's format; features pass
through float32 first, matching the original pipeline's storage — that is
where the 0.0500000007-style values come from). Table keys are sorted
byte-wise, which C++ std::string_view lower_bound requires.

Do NOT overwrite the checked-in src/bot/eval/policy_net.h directly: write to
a scratch path, swap in, build + ctest, and only ship after an A/B round
(CLAUDE.md validation methodology).
"""
import argparse
import json
import os
import sys

import numpy as np

FEATS = [
    "is_move", "is_switch", "mv_physical", "mv_special", "mv_status",
    "mv_priority_pos", "mv_bp", "mv_stab", "mv_eff", "mv_eff_log2",
    "mv_immune", "mv_dmg_score", "mv_repeat", "sw_best_stab_eff",
    "sw_opp_threat", "sw_cand_dmg", "sw_threat_delta", "sw_dmg_delta",
    "our_hp", "opp_hp", "our_boosts", "opp_boosts", "our_alive", "opp_alive",
    "turn", "haz_our", "haz_opp", "opp_last_status", "our_status_bad",
    "st_our_best_dmg", "st_opp_threat_us", "swx_our_hp", "swx_our_boosts",
    "swx_haz_our", "swx_turn", "swx_our_status", "swx_opp_last_status",
    "swx_our_best_dmg", "swx_opp_threat_us", "sw_tgt_hp", "sw_tgt_status",
    "sw_opp_revmove_eff", "sw_opp_revmove_known", "pr_sp_act_log",
    "pr_sp_act_freq", "pr_sw_target_pop", "pr_mv_pop",
]

TAIL = """
// Binary search over a sorted key array; missing key = count 0 (see header
// comment for why that is exactly the training-time fallback).
inline int priorLookup(const std::string_view* keys, const int* cnt, int n,
                       std::string_view key) {
    const std::string_view* end = keys + n;
    const std::string_view* it = std::lower_bound(keys, end, key);
    return (it != end && *it == key) ? cnt[it - keys] : 0;
}

inline int spActCount(const std::string& species, const std::string& action,
                      bool isSwitch) {
    const std::string key = species + (isSwitch ? "|s|" : "|m|") + action;
    return priorLookup(kSpActKeys, kSpActCnt,
                       static_cast<int>(std::size(kSpActKeys)), key);
}

inline int spTot(const std::string& species) {
    return priorLookup(kSpTotKeys, kSpTotCnt,
                       static_cast<int>(std::size(kSpTotKeys)), species);
}

inline int swPop(const std::string& species) {
    return priorLookup(kSwPopKeys, kSwPopCnt,
                       static_cast<int>(std::size(kSwPopKeys)), species);
}

inline int mvPop(const std::string& moveId) {
    return priorLookup(kMvPopKeys, kMvPopCnt,
                       static_cast<int>(std::size(kMvPopKeys)), moveId);
}

// Per-candidate score BEFORE the row softmax. feat = raw (unscaled) features
// in the order above. Clipped logit of the MLP probability, exactly
// train_policy.py: scores = log(max(p,1e-9)) - log(max(1-p,1e-9)).
inline double policyScoreNet(const double* feat) {
    double h1[32];
    for (int j = 0; j < 32; ++j) {
        double a = kB1[j];
        for (int i = 0; i < kFeatures; ++i) {
            const double x = (feat[i] - kScalerMean[i]) / kScalerScale[i];
            a += x * kW1[i * 32 + j];
        }
        h1[j] = a > 0 ? a : 0;
    }
    double z = kB2[0];
    for (int i = 0; i < 32; ++i) z += h1[i] * kW2[i];
    const double p = 1.0 / (1.0 + std::exp(-z));
    return std::log(std::max(p, 1e-9)) - std::log(std::max(1.0 - p, 1e-9));
}

}  // namespace bot::pn
"""


def g9(v):
    return "%.9g" % float(v)


def rounded(a):
    """Round-trip through %.9g: the values the C++ compiler will see."""
    return np.array([float(g9(v)) for v in np.asarray(a).ravel()])


def dbl_array(name, vals):
    return ("inline constexpr double %s[%d] = {%s};\n"
            % (name, len(vals), ", ".join(g9(v) for v in vals)))


def int_array(name, vals):
    return ("inline constexpr int %s[%d] = {%s};\n"
            % (name, len(vals), ", ".join(str(int(v)) for v in vals)))


def sv_array(name, vals):
    return ("inline constexpr std::string_view %s[%d] = {%s};\n"
            % (name, len(vals), ", ".join('"%s"' % v for v in vals)))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--model", required=True)
    ap.add_argument("--tables", required=True)
    ap.add_argument("--features", required=True)
    ap.add_argument("--out", required=True)
    args = ap.parse_args()

    for label, path in (("model", args.model), ("tables", args.tables),
                        ("features", args.features)):
        if not os.path.exists(path):
            sys.exit(f"error: --{label} file not found: {path}")

    m = np.load(args.model)
    W1, b1, W2, b2 = m["W1"], m["b1"], m["W2"], m["b2"]
    mean, scale = m["mean"], m["scale"]
    top1, top3 = float(m["heldout_top1"]), float(m["heldout_top3"])
    F, H = W1.shape
    assert F == len(FEATS) and H == 32 and W2.shape == (H,) and b2.shape == (1,)

    with open(args.tables, encoding="utf-8") as fh:
        tj = json.load(fh)
    meta = tj["meta"]

    # Parity vectors: first held-out decision with >= 5 candidates, first 5
    # rows, stored float32 like the training features.
    test_in = None
    with open(args.features, encoding="utf-8") as fh:
        for line in fh:
            r = json.loads(line)
            if r["split"] == "test" and len(r["feats"]) >= 5:
                test_in = np.asarray(r["feats"][:5], dtype=np.float32)
                break
    assert test_in is not None, "no held-out decision with >= 5 candidates"

    # Reference outputs computed from the ROUNDED constants, mirroring the
    # C++ double math (so the pinned 1e-6 parity holds after printing).
    rW1 = rounded(W1).reshape(F, H)
    rb1, rW2 = rounded(b1), rounded(W2)
    rb2 = rounded(b2)[0]
    rmean, rscale = rounded(mean), rounded(scale)
    x = (rounded(test_in).reshape(5, F) - rmean) / rscale
    h = np.maximum(x @ rW1 + rb1, 0.0)
    z = h @ rW2 + rb2
    p = 1.0 / (1.0 + np.exp(-z))
    test_out = (np.log(np.maximum(p, 1e-9)) - np.log(np.maximum(1.0 - p, 1e-9)))

    sp_act = sorted(tj["sp_act"].items())
    sp_tot = sorted(tj["sp_tot"].items())
    sw_pop = sorted(tj["sw_pop"].items())
    mv_pop = sorted(tj["mv_pop"].items())

    out = []
    out.append("#pragma once\n")
    out.append(
        "// GENERATED by tools/ml/export_policy_net.py — do not edit."
        " Opponent imitation policy:\n"
        "// per-candidate scorer MLP 47-32-1 (relu hidden, logistic out)"
        " trained on\n"
        "// high-Elo human ladder decisions; the caller (bot/policy_prior.cpp)\n"
        "// softmaxes the scores over each decision's candidate set. Held-out\n")
    out.append("// top-1 %.3f / top-3 %.3f. Feature order:\n" % (top1, top3))
    for i in range(0, len(FEATS), 6):
        out.append("// %s\n" % ", ".join(FEATS[i:i + 6]))
    out.append("//\n")
    out.append(
        "// Prior tables: species->action counts thresholded at >= %d (%d\n"
        "// of %d train pairs kept); sp_tot / sw_pop / mv_pop exported in full.\n"
        % (meta["threshold"], meta["pairs_kept"], meta["pairs_total"]))
    out.append(
        "// A missing entry means count 0 — exactly the featurizer's"
        " missing-key\n"
        "// fallback (tools/cpp/policy_featurize.cpp) for pairs unseen in"
        " training:\n"
        "// pr_sp_act_log = log1p(0) = 0, pr_sp_act_freq = 0/(1+tot),\n"
        "// pr_sw_target_pop / pr_mv_pop = 0. No leave-one-out at inference\n"
        "// (LOO only debiases TRAIN rows).\n")
    out.append("\n#include <algorithm>\n#include <cmath>\n#include <string>\n"
               "#include <string_view>\n\nnamespace bot::pn {\n\n")
    out.append("inline constexpr int kFeatures = %d;\n" % F)
    out.append(dbl_array("kScalerMean", mean))
    out.append(dbl_array("kScalerScale", scale))
    out.append(dbl_array("kW1", W1.ravel()))
    out.append(dbl_array("kB1", b1))
    out.append(dbl_array("kW2", W2))
    out.append(dbl_array("kB2", b2))
    out.append(dbl_array("kTestInputs", test_in.ravel()))
    out.append(dbl_array("kTestOutputs", test_out))
    out.append("\n// species|m|moveid and species|s|targetsid -> train-set count\n")
    out.append(sv_array("kSpActKeys", [k for k, _ in sp_act]))
    out.append(int_array("kSpActCnt", [c for _, c in sp_act]))
    out.append("// species -> total train decisions (freq denominator,"
               " unthresholded)\n")
    out.append(sv_array("kSpTotKeys", [k for k, _ in sp_tot]))
    out.append(int_array("kSpTotCnt", [c for _, c in sp_tot]))
    out.append("// switch-target / move popularity across all species\n")
    out.append(sv_array("kSwPopKeys", [k for k, _ in sw_pop]))
    out.append(int_array("kSwPopCnt", [c for _, c in sw_pop]))
    out.append(sv_array("kMvPopKeys", [k for k, _ in mv_pop]))
    out.append(int_array("kMvPopCnt", [c for _, c in mv_pop]))
    out.append(TAIL)

    with open(args.out, "w", encoding="utf-8", newline="\n") as fh:
        fh.write("".join(out))
    print("wrote %s (top1 %.4f top3 %.4f, %d sp_act pairs)"
          % (args.out, top1, top3, len(sp_act)))


if __name__ == "__main__":
    main()
