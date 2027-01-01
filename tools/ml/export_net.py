#!/usr/bin/env python3
"""Turn a trained network (train_net.py --out) into the file the bot loads, and
check that the C++ side computes the same numbers.

    .venv/bin/python tools/ml/export_net.py local/net/trial.pt local/net/trial.net \\
        --check local/net/trial.bin
"""
import argparse
import json
import subprocess
from pathlib import Path

import numpy as np
import torch

from train_net import Data, ValueNet, batch


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("model", type=Path)
    ap.add_argument("out", type=Path)
    ap.add_argument("--check", type=Path, help="a recorded data file to compare on")
    ap.add_argument("--net-check", default="build/fast/net-check")
    a = ap.parse_args()
    saved = torch.load(a.model, weights_only=True)
    layout, shape = saved["layout"], saved["shape"]
    net = ValueNet(layout, **shape)
    net.load_state_dict(saved["state"])
    net.eval()

    first = net.mon_in.weight.detach().numpy()  # (mon, emb + numbers)
    emb = shape["emb"]
    parts = [e.weight.detach().numpy() @ first[:, :emb].T
             for e in (net.species, net.ability, net.item, net.move)]
    parts += [first[:, emb:].T, net.mon_in.bias.detach().numpy()]
    for layer in (net.mon_mid, net.head_in, net.head_mid, net.out):
        parts += [layer.weight.detach().numpy().T, layer.bias.detach().numpy()]
    head = {k: layout[k] for k in ("mon_names", "pair_names", "side_names", "field_names",
                                   "species", "abilities", "items", "moves")}
    head |= {"mon": shape["mon"], "head": shape["head"], "loss": saved["loss"]}
    with open(a.out, "wb") as f:
        f.write(json.dumps(head).encode() + b"\n")
        for p in parts:
            f.write(np.ascontiguousarray(p, np.float32).tobytes())
    print(f"{a.out}: {a.out.stat().st_size // 1024} KB")
    if a.check:
        rows = 2000
        ours = subprocess.run([a.net_check, a.out, a.check, str(rows)], check=True, capture_output=True, text=True)
        ours = np.array(ours.stdout.split(), float)
        with torch.no_grad():
            theirs = net(batch(Data([a.check]), np.arange(len(ours)), "cpu")).numpy()
        worst = np.abs(ours - theirs).max()
        print(f"largest difference over {len(ours)} positions: {worst:.2e}")
        if len(ours) == 0 or worst > 1e-3:
            raise SystemExit("the C++ network disagrees with PyTorch")


if __name__ == "__main__":
    main()
