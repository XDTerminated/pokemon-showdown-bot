#!/usr/bin/env python3
"""Train the value network on whole positions from self-play.

    build/fast/selfplay --data data --games 10000 --iterations 1000 --worlds 4 \\
        --dump-net local/net/trial.bin
    .venv/bin/python tools/ml/train_net.py local/net/trial.bin --out local/net/trial.pt

The network scores a position from one side; the answer is score(us, them) minus
score(them, us), so trading places always flips it. Games are split, never
positions, for the held-out check, and a linear fit on the same summary numbers
the current score uses is trained on the same games as the yardstick.
"""
import argparse
import json
import time
from pathlib import Path

import numpy as np
import torch
from torch import nn
from torch.nn import functional as F

LEAF_SIGMOID = 0.0125  # EvalScale::kLeafSigmoid


class Data:
    """Memory-mapped records; blocks are cut out per batch."""

    def __init__(self, paths):
        self.layout = json.loads(Path(str(paths[0]) + ".json").read_text())
        words = self.layout["words"]
        self.files = []
        for p in paths:
            other = json.loads(Path(str(p) + ".json").read_text())
            if other != self.layout:
                raise SystemExit(f"{p}: recorded with another layout")
            self.files.append(np.memmap(p, np.int16, "r").reshape(-1, words))
        self.starts = np.cumsum([0] + [len(f) for f in self.files])
        self.games = np.concatenate([
            f[:, 0].astype(np.int64) + f[:, 1].astype(np.int64) * 32768 + i * 10**7
            for i, f in enumerate(self.files)])

    def __len__(self):
        return len(self.games)

    def rows(self, index):
        out = np.empty((len(index), self.layout["words"]), np.int16)
        which = np.searchsorted(self.starts, index, "right") - 1
        for i, f in enumerate(self.files):
            at = which == i
            if at.any():
                out[at] = f[index[at] - self.starts[i]]
        return out

    def block(self, rows, name):
        b = self.layout["blocks"][name]
        n = int(np.prod(b["shape"]))
        x = rows[:, b["at"]:b["at"] + n]
        if name not in ("ids", "game"):
            x = x.view(np.float16)
        return torch.from_numpy(np.ascontiguousarray(x)).reshape(-1, *b["shape"])


NAMES = ("ids", "mon", "pair", "side", "field", "result", "v", "pwin")


def batch(data, index, device):
    rows = data.rows(index)
    out = {}
    for n in NAMES:
        x = data.block(rows, n).to(device)
        out[n] = x.long() if n == "ids" else x.float()
    return out


class ValueNet(nn.Module):
    """Every mon through one encoder that also sees its own matchups, then the
    actives and the pooled benches of both sides through a small head."""

    def __init__(self, layout, emb=24, mon=96, head=64, drop=0.0):
        super().__init__()
        self.drop = nn.Dropout(drop)
        self.species = nn.Embedding(len(layout["species"]), emb)
        self.ability = nn.Embedding(len(layout["abilities"]), emb)
        self.item = nn.Embedding(len(layout["items"]), emb)
        self.move = nn.Embedding(len(layout["moves"]), emb)
        for e in (self.species, self.ability, self.item, self.move):
            nn.init.normal_(e.weight, std=0.05)
        # Matchups: against their active, then mean / best / worst over their team.
        self.mon_in = nn.Linear(emb + len(layout["mon_names"]) + 16, mon)
        self.mon_mid = nn.Linear(mon, mon)
        side = len(layout["side_names"]) + len(layout["field_names"])
        self.head_in = nn.Linear(4 * mon + len(layout["side_names"]) + side, head)
        self.head_mid = nn.Linear(head, head)
        self.out = nn.Linear(head, 1)
        nn.init.zeros_(self.out.weight)

    @staticmethod
    def matchups(mon, pair):
        """Per mon: [give, faster, take, slower] vs the active, mean, max, min."""
        give = pair  # (B, 12, 6, 2)
        ours, theirs = pair[:, :6], pair[:, 6:]
        take = torch.cat([theirs.transpose(1, 2), ours.transpose(1, 2)], 1)[..., :1]
        # "hit" on a slot is a share of what it has left; faster is from our side.
        alive = mon[..., 0]
        foe = torch.cat([alive[:, None, 6:].expand(-1, 6, -1),
                         alive[:, None, :6].expand(-1, 6, -1)], 1)[..., None]
        wins = give[..., :1].clamp(max=1) * (give[..., 1:] * 0.5 + 0.5) - take.clamp(max=1)
        x = torch.cat([give, take, wins], -1) * foe
        n = foe.sum(2).clamp(min=1)
        mean = x.sum(2) / n
        high = torch.where(foe > 0, x, torch.full_like(x, -9)).amax(2)
        low = torch.where(foe > 0, x, torch.full_like(x, 9)).amin(2)
        none = foe.sum(2) == 0
        high, low = high.masked_fill(none, 0), low.masked_fill(none, 0)
        return torch.cat([x[:, :, 0], mean, high, low], -1) * alive[..., None]

    def forward(self, b):
        ids, mon = b["ids"], b["mon"]
        alive = mon[..., :1]
        e = (self.species(ids[..., 0]) + self.ability(ids[..., 1]) + self.item(ids[..., 2])
             + self.move(ids[..., 3:]).sum(2))
        e = self.drop(e)
        h = F.relu(self.mon_in(torch.cat([e, mon, self.matchups(mon, b["pair"])], -1)))
        h = self.drop(F.relu(self.mon_mid(h))) * alive
        active = h[:, [0, 6]]
        team = torch.stack([h[:, :6].sum(1), h[:, 6:].sum(1)], 1) / 3
        side, field = b["side"], b["field"]

        def score(i):
            j = 1 - i
            x = torch.cat([active[:, i], team[:, i], active[:, j], team[:, j],
                           side[:, i], side[:, j], field], -1)
            return self.out(F.relu(self.head_mid(F.relu(self.head_in(x)))))[:, 0]

        return score(0) - score(1)


class Linear(nn.Module):
    """Yardstick: the kind of summary the current score adds up."""

    def __init__(self, layout):
        super().__init__()
        self.names = layout["mon_names"]
        n = len(self.names)
        self.team = nn.Linear(n, 1, bias=False)
        self.active = nn.Linear(n, 1, bias=False)
        self.side = nn.Linear(len(layout["side_names"]), 1, bias=False)
        self.match = nn.Linear(4, 1, bias=False)
        for m in self.children():
            nn.init.zeros_(m.weight)

    def forward(self, b):
        mon, pair = b["mon"], b["pair"]
        hit = pair[:, [0, 6], 0, 0].clamp(max=1)
        fast = pair[:, [0, 6], 0, 1]
        ko = (hit >= 1).float()
        m = torch.stack([hit, ko, fast, fast * ko], -1)
        s = (self.team(mon[:, :6].sum(1) - mon[:, 6:].sum(1)) + self.active(mon[:, 0] - mon[:, 6])
             + self.side(b["side"][:, 0] - b["side"][:, 1]) + self.match(m[:, 0] - m[:, 1]))
        return s[:, 0]


def hide_tera(b, names, share):
    """The search gives the opponent a tera in one sampled world only: sometimes
    train on positions where a side's unspent tera is not on the table."""
    first, last = names.index("p_normal"), names.index("p_stellar")
    k = names.index("can_tera")
    keep = (torch.rand(len(b["mon"]), 2, device=b["mon"].device) >= share).float()
    keep = keep.repeat_interleave(6, 1)
    mon = b["mon"].clone()
    mon[..., k] *= keep
    mon[..., first:last + 1] *= keep[..., None]
    b["mon"] = mon


def target(b, blend):
    """The result, blended with what both searches believed (A's view)."""
    q = torch.sigmoid(LEAF_SIGMOID * torch.stack([b["v"][:, 0], -b["v"][:, 1]], 1))
    ok = (b["pwin"] >= 0).float()
    n = ok.sum(1)
    search = (q * ok).sum(1) / n.clamp(min=1)
    y = b["result"][:, 0]
    return torch.where(n > 0, (1 - blend) * y + blend * search, y)


@torch.no_grad()
def evaluate(models, data, index, weights, device, names):
    """Held-out log loss on results, for every model and for the search's own value."""
    totals = {k: 0.0 for k in [*models, "search"]}
    for at in range(0, len(index), 8192):
        part = index[at:at + 8192]
        b = batch(data, part, device)
        w = weights[part]
        y = b["result"][:, 0].cpu().numpy()
        logits = {k: m(b).cpu().numpy() for k, m in models.items()}
        s = torch.stack([b["v"][:, 0], -b["v"][:, 1]], 1).mean(1).cpu().numpy() * LEAF_SIGMOID
        logits["search"] = s
        for k, z in logits.items():
            ll = np.logaddexp(0, z) - y * z
            totals[k] += float((w * ll).sum())
    return {k: v / weights[index].sum() for k, v in totals.items()}


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("data", type=Path, nargs="+")
    ap.add_argument("--out", type=Path)
    ap.add_argument("--games", type=int, default=0, help="use only this many training games")
    ap.add_argument("--epochs", type=int, default=12)
    ap.add_argument("--batch", type=int, default=1024)
    ap.add_argument("--lr", type=float, default=2e-3)
    ap.add_argument("--decay", type=float, default=0.02)
    ap.add_argument("--dropout-tera", type=float, default=0.3)
    ap.add_argument("--blend", type=float, default=0.5, help="share of the search's value in the target")
    ap.add_argument("--emb", type=int, default=24)
    ap.add_argument("--mon", type=int, default=96)
    ap.add_argument("--head", type=int, default=64)
    ap.add_argument("--drop", type=float, default=0.0)
    ap.add_argument("--seed", type=int, default=1)
    a = ap.parse_args()
    torch.manual_seed(a.seed)
    rng = np.random.default_rng(a.seed)
    device = "mps" if torch.backends.mps.is_available() else "cpu"

    data = Data(a.data)
    games, inverse, count = np.unique(data.games, return_inverse=True, return_counts=True)
    weights = (1.0 / np.sqrt(count[inverse])).astype(np.float32)  # long games do not drown short ones
    held = np.random.default_rng(7).permutation(len(games))  # the same split for every run
    n_val = min(len(games) // 10, 5000)
    val = np.flatnonzero(np.isin(inverse, held[:n_val]))
    train_games = held[n_val:]
    if a.games:
        train_games = train_games[:a.games]
    train = np.flatnonzero(np.isin(inverse, train_games))

    names = data.layout["mon_names"]
    models = {"net": ValueNet(data.layout, a.emb, a.mon, a.head, a.drop).to(device),
              "linear": Linear(data.layout).to(device)}
    size = sum(p.numel() for p in models["net"].parameters())
    dense = sum(p.numel() for n, p in models["net"].named_parameters() if p.dim() == 2 and "." in n
                and n.split(".")[0] not in ("species", "ability", "item", "move"))
    print(f"{len(train_games)} training games ({len(train)} positions), {n_val} held out "
          f"({len(val)}); {size} weights, {dense} outside the name tables; {device}", flush=True)

    steps = a.epochs * (len(train) // a.batch)
    opt = {"net": torch.optim.AdamW(models["net"].parameters(), a.lr, weight_decay=a.decay),
           "linear": torch.optim.AdamW(models["linear"].parameters(), 1e-2, weight_decay=0)}
    plan = {k: torch.optim.lr_scheduler.OneCycleLR(o, o.param_groups[0]["lr"], total_steps=steps + 1, pct_start=0.1)
            for k, o in opt.items()}
    best, best_state = 9.0, None
    for epoch in range(a.epochs):
        t0, order, running = time.time(), rng.permutation(train), 0.0
        for at in range(0, len(order) - a.batch + 1, a.batch):
            part = np.sort(order[at:at + a.batch])
            b = batch(data, part, device)
            hide_tera(b, names, a.dropout_tera)
            y = target(b, a.blend)
            w = torch.from_numpy(weights[part]).to(device)
            for k, m in models.items():
                loss = (w * F.binary_cross_entropy_with_logits(m(b), y, reduction="none")).sum() / w.sum()
                opt[k].zero_grad(set_to_none=True)
                loss.backward()
                nn.utils.clip_grad_norm_(m.parameters(), 1.0)
                opt[k].step()
                plan[k].step()
        for m in models.values():
            m.eval()
        r = evaluate(models, data, val, weights, device, names)
        for m in models.values():
            m.train()
        print(f"epoch {epoch + 1}: " + "  ".join(f"{k} {v:.4f}" for k, v in r.items())
              + f"  ({time.time() - t0:.0f}s)", flush=True)
        if r["net"] < best:
            best = r["net"]
            best_state = {k: v.detach().cpu().clone() for k, v in models["net"].state_dict().items()}
    print(f"best net {best:.4f}, linear {r['linear']:.4f}: {r['linear'] - best:+.4f}")
    if a.out:
        torch.save({"state": best_state, "layout": data.layout,
                    "shape": {"emb": a.emb, "mon": a.mon, "head": a.head}, "loss": float(best)}, a.out)


if __name__ == "__main__":
    main()
