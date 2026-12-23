# -*- coding: utf-8 -*-
"""im2 opponent-imitation policy trainer (the policy_net pipeline).

    python tools/ml/train_policy.py --features policy_feats.jsonl \
        --out policy_model.npz

Input is tools/cpp/policy_featurize.cpp's output: one JSON object per human
decision with the per-candidate 47-feature matrix (the SAME features live
inference computes — bot/eval/policy_features.cpp), the chosen candidate's
index and the train/test split (deterministic replay-id hash, whole games on
one side).

Model: per-candidate scorer MLP 47-32-1 (relu hidden, linear score head),
trained LISTWISE — softmax cross-entropy of the scores over each decision's
candidate set against the chosen candidate. The exported C++ header stores
the score head behind a sigmoid and inverts it with a clipped logit
(policy_net.h policyScoreNet), which is the identity on the raw score, so
training the raw score directly is exactly what serves.

Standardization (mean/population-std per feature) is fitted on TRAIN
candidate rows only and exported with the weights; zero-variance features
get scale 1.

Hyperparameters (defaults; all overridable by flag):
    epochs 40, Adam lr 1e-3 (halved at epoch 25 and 35), batch 256
    decisions, He init, seed 0, no weight decay. Numpy only, float64
    weights over float32-loaded features (matching the original pipeline's
    float32 feature storage, visible in the exported parity vectors'
    0.0500000007-style values).

Reports held-out top-1 / top-3 accuracy over decisions (benchmark from the
shipped header: 0.318 / 0.628) plus the same on train, and saves everything
export_policy_net.py needs into the .npz.
"""
import argparse
import json
import sys

import numpy as np


def load(path):
    """-> X (N,47) float32, groups: list of (offset, length, chosen), splits."""
    feats = []
    groups = []
    splits = []
    off = 0
    try:
        fh = open(path, "r", encoding="utf-8")
    except FileNotFoundError:
        sys.exit(f"error: features file not found: {path} "
                 "(produce it with build/release/policy-featurize)")
    with fh:
        for line in fh:
            if not line.strip():
                continue
            r = json.loads(line)
            f = r["feats"]
            feats.append(np.asarray(f, dtype=np.float32))
            groups.append((off, len(f), r["chosen"]))
            splits.append(r["split"] == "train")
            off += len(f)
    X = np.concatenate(feats, axis=0)
    return X, groups, np.asarray(splits, dtype=bool)


def pad_batch(X, groups, idxs, maxlen):
    """-> Xb (B,L,47), mask (B,L), chosen (B,)"""
    B = len(idxs)
    F = X.shape[1]
    Xb = np.zeros((B, maxlen, F), dtype=np.float64)
    mask = np.zeros((B, maxlen), dtype=bool)
    chosen = np.zeros(B, dtype=np.int64)
    for k, gi in enumerate(idxs):
        off, n, ch = groups[gi]
        Xb[k, :n] = X[off:off + n]
        mask[k, :n] = True
        chosen[k] = ch
    return Xb, mask, chosen


def forward(Xb, W1, b1, W2, b2):
    H = Xb @ W1 + b1            # (B,L,32)
    Hr = np.maximum(H, 0.0)
    z = Hr @ W2 + b2            # (B,L)
    return H, Hr, z


def accuracy(X, groups, sel, W1, b1, W2, b2, mean, scale):
    top1 = 0
    top3 = 0
    n = 0
    idxs = [i for i in range(len(groups)) if sel[i]]
    for start in range(0, len(idxs), 4096):
        chunk = idxs[start:start + 4096]
        maxlen = max(groups[i][1] for i in chunk)
        Xb, mask, chosen = pad_batch(X, groups, chunk, maxlen)
        Xb = (Xb - mean) / scale
        _, _, z = forward(Xb, W1, b1, W2, b2)
        z[~mask] = -np.inf
        order = np.argsort(-z, axis=1)
        top1 += int(np.sum(order[:, 0] == chosen))
        top3 += int(np.sum(np.any(order[:, :3] == chosen[:, None], axis=1)))
        n += len(chunk)
    return top1 / n, top3 / n, n


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--features", required=True)
    ap.add_argument("--out", required=True)
    ap.add_argument("--epochs", type=int, default=40)
    ap.add_argument("--lr", type=float, default=1e-3)
    ap.add_argument("--batch", type=int, default=256)
    ap.add_argument("--hidden", type=int, default=32)
    ap.add_argument("--seed", type=int, default=0)
    args = ap.parse_args()

    X, groups, is_train = load(args.features)
    F = X.shape[1]
    tr = [i for i in range(len(groups)) if is_train[i]]
    print("decisions=%d (train=%d test=%d) candidate rows=%d features=%d"
          % (len(groups), len(tr), len(groups) - len(tr), X.shape[0], F))

    # Standardization on TRAIN candidate rows only (population std, ddof=0).
    tr_rows = np.concatenate(
        [np.arange(groups[i][0], groups[i][0] + groups[i][1]) for i in tr])
    Xtr = X[tr_rows].astype(np.float64)
    mean = Xtr.mean(axis=0)
    scale = Xtr.std(axis=0)
    scale[scale == 0.0] = 1.0
    del Xtr

    rng = np.random.default_rng(args.seed)
    H = args.hidden
    W1 = rng.normal(0.0, np.sqrt(2.0 / F), size=(F, H))
    b1 = np.zeros(H)
    W2 = rng.normal(0.0, np.sqrt(2.0 / H), size=H)
    b2 = 0.0

    # Adam state.
    ms = [np.zeros_like(W1), np.zeros_like(b1), np.zeros_like(W2), 0.0]
    vs = [np.zeros_like(W1), np.zeros_like(b1), np.zeros_like(W2), 0.0]
    beta1, beta2, eps = 0.9, 0.999, 1e-8
    step = 0

    for epoch in range(1, args.epochs + 1):
        lr = args.lr * (0.5 ** ((epoch > 25) + (epoch > 35)))
        order = np.array(tr)
        rng.shuffle(order)
        tot_loss = 0.0
        nb = 0
        for start in range(0, len(order), args.batch):
            idxs = order[start:start + args.batch]
            maxlen = max(groups[i][1] for i in idxs)
            Xb, mask, chosen = pad_batch(X, groups, idxs, maxlen)
            Xb = (Xb - mean) / scale
            Hpre, Hr, z = forward(Xb, W1, b1, W2, b2)
            z = np.where(mask, z, -np.inf)
            zmax = z.max(axis=1, keepdims=True)
            ez = np.exp(z - zmax)
            p = ez / ez.sum(axis=1, keepdims=True)      # (B,L)
            B = len(idxs)
            tot_loss += float(-np.log(
                np.maximum(p[np.arange(B), chosen], 1e-12)).sum())
            nb += B

            dz = p.copy()
            dz[np.arange(B), chosen] -= 1.0
            dz /= B                                     # (B,L)
            dz[~mask] = 0.0
            dW2 = np.einsum("blh,bl->h", Hr, dz)
            db2 = dz.sum()
            dHr = dz[:, :, None] * W2[None, None, :]
            dHr[Hpre <= 0.0] = 0.0
            dW1 = np.einsum("blf,blh->fh", Xb, dHr)
            db1 = dHr.sum(axis=(0, 1))

            step += 1
            for slot, (wref, g) in enumerate(
                    ((W1, dW1), (b1, db1), (W2, dW2), (None, db2))):
                ms[slot] = beta1 * ms[slot] + (1 - beta1) * g
                vs[slot] = beta2 * vs[slot] + (1 - beta2) * (g * g)
                mhat = ms[slot] / (1 - beta1 ** step)
                vhat = vs[slot] / (1 - beta2 ** step)
                upd = lr * mhat / (np.sqrt(vhat) + eps)
                if wref is None:
                    b2 -= upd
                else:
                    wref -= upd
        msg = "epoch %2d loss %.4f" % (epoch, tot_loss / nb)
        if epoch % 5 == 0 or epoch == args.epochs:
            t1, t3, _ = accuracy(X, groups, ~is_train, W1, b1, W2, b2, mean, scale)
            msg += "  heldout top1 %.3f top3 %.3f" % (t1, t3)
        print(msg)
        sys.stdout.flush()

    t1, t3, n = accuracy(X, groups, ~is_train, W1, b1, W2, b2, mean, scale)
    tt1, tt3, tn = accuracy(X, groups, is_train, W1, b1, W2, b2, mean, scale)
    print("FINAL heldout (n=%d): top1 %.4f top3 %.4f   [benchmark 0.318/0.628]"
          % (n, t1, t3))
    print("FINAL train   (n=%d): top1 %.4f top3 %.4f" % (tn, tt1, tt3))

    np.savez(args.out, W1=W1, b1=b1, W2=W2, b2=np.array([b2]),
             mean=mean, scale=scale,
             heldout_top1=t1, heldout_top3=t3, seed=args.seed)
    print("saved", args.out)


if __name__ == "__main__":
    main()
