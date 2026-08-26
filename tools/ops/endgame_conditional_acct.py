# Paired v4 conditionals: <=3-mon endgame WR, 2v1-ahead conversion, and true
# 1v1 conversion for A (fix25) vs B (fix23) from the ladder run.
import json
import re

SP = r"C:\Users\sgupt\AppData\Local\Temp\claude\c--ProgramFolder-pokemon-showdown-bot\e650a5f2-53e7-45f5-a484-14c9035cd74e\scratchpad"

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
    reach3, ahead21, one1 = set(), set(), set()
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
                if oa == 1 and pa == 1:
                    one1.add(b)
    return reach3, ahead21, one1

for side, label in (("acctA", "A fix27"), ("acctB", "B fix25")):
    o = outcomes(rf"{SP}\{side}\v5-combined.txt")
    r3, a21, o11 = buckets(rf"{SP}\{side}\decisions.jsonl", set(o))
    n = len(o)
    for name, bucket in (("reach<=3", r3), ("2v1-ahead", a21), ("true 1v1", o11)):
        k = len(bucket)
        w = sum(1 for b in bucket if o[b])
        pct = 100.0 * w / k if k else 0.0
        print(f"{label}: {name}: {w}/{k} = {pct:.1f}%  ({k}/{n} = {100.0*k/n:.1f}% of games)")

