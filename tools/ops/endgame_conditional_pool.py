# Pre-registered conditional for the fix25 gauntlet: WR in games reaching
# <=3-living-mon endgames (hidden==0), and specifically 2v1-ahead
# (ourAlive==2, oppAlive==1), per side, pooled across the given run dirs.
import json
import re
import sys

RUNS = sys.argv[1:]

def outcomes(log_path):
    out = {}
    pat = re.compile(r"\[battle\] (WON|LOST) (battle-\S+)")
    with open(log_path, encoding="utf-8", errors="replace") as f:
        for line in f:
            m = pat.search(line)
            if m:
                out[m.group(2)] = m.group(1) == "WON"
    return out

def buckets(decisions_path, battles):
    reach3 = set()   # ever at ourAlive + oppAlive <= 3, hidden == 0
    ahead21 = set()  # ever at ourAlive == 2, oppAlive == 1, hidden == 0
    with open(decisions_path, encoding="utf-8", errors="replace") as f:
        for line in f:
            try:
                r = json.loads(line)
            except json.JSONDecodeError:
                continue
            b = r.get("battle")
            if b not in battles or r.get("hidden") != 0:
                continue
            oa, pa = r.get("ourAlive"), r.get("oppAlive")
            if oa is None or pa is None:
                continue
            if oa + pa <= 3:
                reach3.add(b)
                if oa == 2 and pa == 1:
                    ahead21.add(b)
    return reach3, ahead21

for side, label in (("A", "A"), ("B", "B")):
    o, r3, a21 = {}, set(), set()
    for run in RUNS:
        oo = outcomes(rf"{run}\bot{side}-out.log")
        rr, aa = buckets(rf"{run}\{side}\decisions.jsonl", set(oo))
        o.update(oo); r3 |= rr; a21 |= aa
    n = len(o)
    for name, bucket in (("reach<=3", r3), ("2v1-ahead", a21)):
        k = len(bucket)
        w = sum(1 for b in bucket if o[b])
        pct = 100.0 * w / k if k else 0.0
        print(f"{label}: {name}: {w}/{k} = {pct:.1f}%  ({k}/{n} games reached)")
