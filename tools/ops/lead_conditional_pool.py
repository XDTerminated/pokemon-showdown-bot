# fix26 round conditionals: held-lead rate at pwin >= 0.7, and conversion of
# +1-mon leads at turn >= 25, per side, across the given A/B run dirs.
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
    lead = set()      # ever pwin >= 0.7
    plus1_25 = set()  # alive diff exactly +1 at any turn >= 25
    with open(decisions_path, encoding="utf-8", errors="replace") as f:
        for line in f:
            try:
                r = json.loads(line)
            except json.JSONDecodeError:
                continue
            b = r.get("battle")
            if b not in battles:
                continue
            if (r.get("pwin") or 0) >= 0.7:
                lead.add(b)
            if (r.get("turn") or 0) >= 25 and r.get("ourAlive") is not None:
                if r["ourAlive"] - (r.get("oppAlive") or 0) == 1:
                    plus1_25.add(b)
    return lead, plus1_25

for side, label in (("A", "A"), ("B", "B")):
    o, lead, p125 = {}, set(), set()
    for run in RUNS:
        oo = outcomes(rf"{run}\bot{side}-out.log")
        ll, pp = buckets(rf"{run}\{side}\decisions.jsonl", set(oo))
        o.update(oo); lead |= ll; p125 |= pp
    for name, bucket in (("held-lead@0.7", lead), ("+1-mon@t25", p125)):
        k = len(bucket)
        w = sum(1 for b in bucket if o[b])
        pct = 100.0 * w / k if k else 0.0
        print(f"{label}: {name}: {w}/{k} = {pct:.1f}%")
