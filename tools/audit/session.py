# -*- coding: utf-8 -*-
"""Session-audit library: everything the per-session sNN_*.py scratchpad
scripts used to copy-paste, parameterized.

A "session" is one grind log (the bot's stdout) plus a replay cache directory.
Replays are the source of truth for ratings — the public rating API 404s for
these accounts — and for anything the decision log doesn't carry.

Usage:
    s = Session(log_path, cache_dir, bot_name="ExistingBalance376")
    s.fetch_replays()
    print(s.implied_strength())        # (elo, se, n, wins, opp_mean)
"""
import io
import json
import math
import os
import re
import time
import urllib.request
from collections import Counter, defaultdict
from concurrent.futures import ThreadPoolExecutor
from html import unescape

DECISIONS_DEFAULT = r"c:\ProgramFolder\pokemon-showdown-bot\decisions.jsonl"

_RESULT = re.compile(r"\[battle\] (WON|LOST|TIED) (battle-\S+)")


class Session:
    def __init__(self, log_path, cache_dir, bot_name="ExistingBalance376",
                 decisions_path=DECISIONS_DEFAULT):
        self.log_path = log_path
        self.cache_dir = cache_dir
        self.bot_name = bot_name
        self.decisions_path = decisions_path
        os.makedirs(cache_dir, exist_ok=True)

    # ---- games ----
    def games(self):
        """[(index, battle_id, 'W'|'L')] in completion order; ties dropped."""
        out = []
        with io.open(self.log_path, encoding="utf-8", errors="replace") as f:
            for line in f:
                m = _RESULT.search(line)
                if m and m.group(1) != "TIED":
                    out.append((len(out), m.group(2),
                                "W" if m.group(1) == "WON" else "L"))
        return out

    # ---- replays ----
    def replay_path(self, battle_id):
        return os.path.join(self.cache_dir, battle_id[len("battle-"):] + ".json")

    def fetch_replays(self, workers=6):
        def fetch(item):
            _, bid, _ = item
            path = self.replay_path(bid)
            if os.path.exists(path) and os.path.getsize(path) > 100:
                return "cached"
            url = f"https://replay.pokemonshowdown.com/{bid[len('battle-'):]}.json"
            req = urllib.request.Request(url,
                                         headers={"User-Agent": "Mozilla/5.0 audit"})
            for attempt in range(3):
                try:
                    with urllib.request.urlopen(req, timeout=30) as r:
                        data = r.read()
                    json.loads(data)
                    with open(path, "wb") as f:
                        f.write(data)
                    return "ok"
                except Exception as e:
                    if "404" in str(e):
                        return "404"
                    time.sleep(2 * (attempt + 1))
            return "fail"

        with ThreadPoolExecutor(workers) as ex:
            return Counter(ex.map(fetch, self.games()))

    def ratings(self, battle_id):
        """(our_pre, opp_pre, our_post) from the cached replay, None if absent."""
        path = self.replay_path(battle_id)
        if not os.path.exists(path):
            return None, None, None
        with open(path, encoding="utf-8") as f:
            d = json.load(f)
        our_pre = opp_pre = our_post = None
        for ln in d["log"].split("\n"):
            if ln.startswith("|player|"):
                parts = ln.split("|")
                if len(parts) >= 6 and parts[5].strip().isdigit():
                    if parts[3] == self.bot_name:
                        our_pre = int(parts[5])
                    else:
                        opp_pre = int(parts[5])
            elif ln.startswith("|raw|") and "rating:" in ln:
                txt = unescape(ln)
                m = re.search(re.escape(self.bot_name) +
                              r"'s rating: (\d+) [^\d]*?(\d+)</strong>", txt)
                if m:
                    if our_pre is None:
                        our_pre = int(m.group(1))
                    our_post = int(m.group(2))
        return our_pre, opp_pre, our_post

    # ---- implied strength ----
    @staticmethod
    def _implied(opps, wins):
        def expected(r):
            return sum(1.0 / (1.0 + 10 ** ((o - r) / 400.0)) for o in opps)
        lo, hi = 600.0, 2400.0
        for _ in range(80):
            mid = (lo + hi) / 2
            if expected(mid) < wins:
                lo = mid
            else:
                hi = mid
        r = (lo + hi) / 2
        slope = (expected(r + 1) - expected(r - 1)) / 2
        se_w = math.sqrt(sum((lambda e: e * (1 - e))
                             (1.0 / (1.0 + 10 ** ((o - r) / 400.0))) for o in opps))
        return r, (se_w / slope if slope else float("nan"))

    def implied_strength(self, games=None):
        """(elo, se, n, wins, opp_mean) over rated games. NOTE the ±50-60 Elo
        session-level environment term: never compare across sessions."""
        rows = []
        for i, bid, res in (games if games is not None else self.games()):
            _, opp, _ = self.ratings(bid)
            if opp is not None:
                rows.append((opp, res))
        opps = [o for o, _ in rows]
        wins = sum(1 for _, r in rows if r == "W")
        elo, se = self._implied(opps, wins)
        return elo, se, len(rows), wins, (sum(opps) / len(opps) if opps else 0)

    # ---- decision log ----
    def decisions(self):
        """battle_id -> [decision rows] (deduped, turn-sorted) for this
        session's games."""
        wanted = {b for _, b, _ in self.games()}
        by = defaultdict(list)
        dec = json.JSONDecoder()
        with io.open(self.decisions_path, encoding="utf-8") as f:
            for line in f:
                line = line.strip()
                pos = 0
                while pos < len(line):
                    try:
                        r, end = dec.raw_decode(line, pos)
                    except json.JSONDecodeError:
                        break
                    pos = end
                    while pos < len(line) and line[pos] in " \t,":
                        pos += 1
                    if r.get("type") == "decision" and r.get("battle") in wanted:
                        by[r["battle"]].append(r)
        for b in by:
            seen = set()
            out = []
            for d in by[b]:
                key = (d.get("turn"), d.get("choice"), round(d.get("v", 0), 3),
                       d.get("our", {}).get("species"))
                if key not in seen:
                    seen.add(key)
                    out.append(d)
            by[b] = sorted(out, key=lambda x: x.get("turn", 0))
        return by

    # ---- standard report pieces ----
    def blown_leads(self, thresholds=(0.7, 0.8)):
        gs = self.games()
        by = self.decisions()
        out = {}
        for thr in thresholds:
            reached = [(b, r) for _, b, r in gs
                       if any(d.get("pwin", 0) >= thr for d in by.get(b, []))]
            blown = sum(1 for _, r in reached if r == "L")
            out[thr] = (blown, len(reached))
        return out

    def loss_taxonomy(self):
        gs = self.games()
        by = self.decisions()
        cat = Counter()
        for _, b, r in gs:
            if r != "L":
                continue
            peak = max((d.get("pwin", 0) for d in by.get(b, [])), default=0)
            if peak >= 0.8:
                cat["blown >=80%"] += 1
            elif peak >= 0.7:
                cat["blown 70-80%"] += 1
            elif peak >= 0.55:
                cat["modestly ahead"] += 1
            else:
                cat["never ahead"] += 1
        return cat


def paired_difference(sess_a, sess_b, clip_to_overlap=True):
    """Drift-free build comparison: implied-strength difference of two
    sessions played in the SAME time window on two accounts. Clips the longer
    session to the shorter's last battle id (ids are globally chronological).
    Returns (diff, sd, z, p, detail_a, detail_b)."""
    ga, gb = sess_a.games(), sess_b.games()
    if clip_to_overlap and ga and gb:
        def bid_num(bid):
            m = re.match(r"battle-gen9randombattle-(\d+)", bid)
            return int(m.group(1)) if m else 0
        cut = min(max(bid_num(b) for _, b, _ in ga),
                  max(bid_num(b) for _, b, _ in gb))
        ga = [g for g in ga if bid_num(g[1]) <= cut]
        gb = [g for g in gb if bid_num(g[1]) <= cut]
    a = sess_a.implied_strength(ga)
    b = sess_b.implied_strength(gb)
    diff = a[0] - b[0]
    sd = math.sqrt(a[1] ** 2 + b[1] ** 2)
    z = diff / sd if sd else float("nan")
    p = 2 * (1 - 0.5 * (1 + math.erf(abs(z) / math.sqrt(2))))
    return diff, sd, z, p, a, b
