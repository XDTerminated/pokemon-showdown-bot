# -*- coding: utf-8 -*-
"""Session-audit library: everything the per-session sNN_*.py scratchpad
scripts used to copy-paste, parameterized.

A "session" is one grind log (the bot's stdout) plus a replay cache directory.
Replays are the source of truth for ratings — the public rating API 404s for
these accounts — and for anything the decision log doesn't carry.

Usage:
    s = Session(log_path, cache_dir, bot_name="<the account that played the log>")
    s.fetch_replays()
    print(s.implied_strength())        # (elo, se, n, wins, opp_mean)

Module-level helpers shared with tools/audit/conditionals.py:
    iter_decisions(path)   tolerant decisions.jsonl reader
    outcomes(log_path)     battle id -> won? from a grind log
    endgame_buckets(...)   / lead_buckets(...)  conditional-analysis sets
"""
import io
import json
import math
import os
import re
import sys
import time
import urllib.error
import urllib.request
from collections import Counter, defaultdict
from concurrent.futures import ThreadPoolExecutor
from html import unescape

# Relative to the cwd: each bot instance writes its own decisions.jsonl into
# its working directory, so run the audit from (or point --decisions at) the
# directory of the instance that played the log.
DECISIONS_DEFAULT = "decisions.jsonl"

_RESULT = re.compile(r"\[battle\] (WON|LOST|TIED) (battle-\S+)")
_BID_NUM = re.compile(r"battle-gen9randombattle-(\d+)")


def open_or_die(path, what, **kw):
    """open() with a clear message when the input file is missing."""
    try:
        return io.open(path, encoding="utf-8", **kw)
    except FileNotFoundError:
        sys.exit(f"error: {what} not found: {path}")


def bid_num(bid):
    """Numeric part of a battle id (ids are globally chronological)."""
    m = _BID_NUM.match(bid)
    return int(m.group(1)) if m else 0


def iter_decisions(path, wanted=None):
    """Yield the JSON rows of a decisions.jsonl file. Tolerant: several
    objects glued onto one line (concurrent writers) are split with
    raw_decode, unparseable fragments are skipped. `wanted` (a set of battle
    ids) filters rows by their "battle" field."""
    dec = json.JSONDecoder()
    with open_or_die(path, "decision log", errors="replace") as f:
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
                if not isinstance(r, dict):
                    continue
                if wanted is not None and r.get("battle") not in wanted:
                    continue
                yield r


def outcomes(log_path):
    """battle id -> True (won) / False (lost) from a grind log; ties dropped."""
    out = {}
    with open_or_die(log_path, "grind log", errors="replace") as f:
        for line in f:
            m = _RESULT.search(line)
            if m and m.group(1) != "TIED":
                out[m.group(2)] = m.group(1) == "WON"
    return out


def endgame_buckets(decisions_path, battles):
    """Sets of battle ids that ever reached (all opponent mons revealed,
    hidden == 0): <=3 living mons total, 2v1 ahead, and a true 1v1.
    Returns {"reach<=3": set, "2v1-ahead": set, "true 1v1": set}."""
    reach3, ahead21, one1 = set(), set(), set()
    for r in iter_decisions(decisions_path, battles):
        if r.get("hidden") != 0:
            continue
        oa, pa = r.get("ourAlive"), r.get("oppAlive")
        if oa is None or pa is None:
            continue
        if oa + pa <= 3:
            b = r["battle"]
            reach3.add(b)
            if oa == 2 and pa == 1:
                ahead21.add(b)
            if oa == 1 and pa == 1:
                one1.add(b)
    return {"reach<=3": reach3, "2v1-ahead": ahead21, "true 1v1": one1}


def lead_buckets(decisions_path, battles, pwin_thr=0.7, late_turn=25):
    """Sets of battle ids that ever held pwin >= pwin_thr, and that ever sat
    at exactly +1 living mon at turn >= late_turn.
    Returns {"held-lead@0.7": set, "+1-mon@t25": set}."""
    lead, plus1 = set(), set()
    for r in iter_decisions(decisions_path, battles):
        b = r["battle"]
        if (r.get("pwin") or 0) >= pwin_thr:
            lead.add(b)
        if (r.get("turn") or 0) >= late_turn and r.get("ourAlive") is not None:
            if r["ourAlive"] - (r.get("oppAlive") or 0) == 1:
                plus1.add(b)
    return {f"held-lead@{pwin_thr}": lead, f"+1-mon@t{late_turn}": plus1}


def bucket_report(label, results, buckets):
    """Print 'label: bucket: w/k = pct% (k/n of games)' per bucket."""
    n = len(results)
    for name, bucket in buckets.items():
        k = len(bucket)
        w = sum(1 for b in bucket if results.get(b))
        pct = 100.0 * w / k if k else 0.0
        share = 100.0 * k / n if n else 0.0
        print(f"{label}: {name}: {w}/{k} = {pct:.1f}%  ({k}/{n} = {share:.1f}% of games)")


class Session:
    def __init__(self, log_path, cache_dir, bot_name, decisions_path=DECISIONS_DEFAULT):
        self.log_path = log_path
        self.cache_dir = cache_dir
        self.bot_name = bot_name
        self.decisions_path = decisions_path
        os.makedirs(cache_dir, exist_ok=True)

    # ---- games ----
    def games(self):
        """[(index, battle_id, 'W'|'L')] in completion order; ties dropped."""
        out = []
        with open_or_die(self.log_path, "grind log", errors="replace") as f:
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
                except urllib.error.HTTPError as e:
                    if e.code == 404:
                        return "404"
                    delay = 2 * (attempt + 1)
                    if e.code == 429:
                        # Honour Retry-After (seconds) when the server sends it.
                        ra = e.headers.get("Retry-After") if e.headers else None
                        if ra and ra.strip().isdigit():
                            delay = max(delay, int(ra.strip()))
                    time.sleep(delay)
                except Exception:
                    time.sleep(2 * (attempt + 1))
            return "fail"

        with ThreadPoolExecutor(workers) as ex:
            return Counter(ex.map(fetch, self.games()))

    def _load_replay(self, battle_id):
        """Cached replay JSON, or None. A corrupt cache file (truncated
        download, disk hiccup) is deleted so the next fetch_replays() refetches
        it instead of every reader crashing on it."""
        path = self.replay_path(battle_id)
        if not os.path.exists(path):
            return None
        try:
            with io.open(path, encoding="utf-8") as f:
                return json.load(f)
        except (ValueError, UnicodeDecodeError, OSError) as e:
            print(f"[warn] corrupt replay cache {path} ({e}); deleting for refetch",
                  file=sys.stderr)
            try:
                os.remove(path)
            except OSError:
                pass
            return None

    def ratings(self, battle_id):
        """(our_pre, opp_pre, our_post) from the cached replay, None if absent."""
        d = self._load_replay(battle_id)
        if d is None or not isinstance(d.get("log"), str):
            return None, None, None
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
        """(elo, se) solving sum(E[win_i]) == wins by bisection. Degenerate
        inputs (no games, or a perfect/zero record) have no finite solution:
        the bisection would pin at the 600/2400 bracket edge and the SE would
        collapse, so return nan for both and say so."""
        n = len(opps)
        if n == 0 or wins <= 0 or wins >= n:
            print(f"[warn] implied strength undefined for {wins}/{n} wins "
                  "(needs at least one win and one loss)", file=sys.stderr)
            return float("nan"), float("nan")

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
        for r in iter_decisions(self.decisions_path, wanted):
            if r.get("type") == "decision":
                by[r["battle"]].append(r)
        for b in by:
            seen = set()
            out = []
            for d in by[b]:
                # schema 2 logs v as null for shortcut rows (no search ran)
                key = (d.get("turn"), d.get("choice"), round(d.get("v") or 0, 3),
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


def clip_to_overlap(ga, gb):
    """Restrict two game lists to the battle-id window both sessions cover:
    ids are globally chronological, so the overlap is [max of the two first
    ids, min of the two last ids]. A side that started late or ran on longer
    contributes nothing outside the window."""
    if not ga or not gb:
        return ga, gb
    start = max(min(bid_num(b) for _, b, _ in ga),
                min(bid_num(b) for _, b, _ in gb))
    cut = min(max(bid_num(b) for _, b, _ in ga),
              max(bid_num(b) for _, b, _ in gb))
    ga = [g for g in ga if start <= bid_num(g[1]) <= cut]
    gb = [g for g in gb if start <= bid_num(g[1]) <= cut]
    return ga, gb


def rated_rows(sess, games):
    """[(opp_rating, won)] over the games with a cached opponent rating."""
    rows = []
    for _, bid, res in games:
        _, opp, _ = sess.ratings(bid)
        if opp is not None:
            rows.append((opp, res == "W"))
    return rows


def bootstrap_diff_ci(rows_a, rows_b, reps=2000, seed=1, level=0.95):
    """Bootstrap CI on the implied-strength DIFFERENCE (A - B): each side's
    games [(opp_rating, won)] are resampled with replacement `reps` times,
    each resample solved for its implied strength (vectorized bisection over
    numpy), and the (1-level)/2 .. 1-(1-level)/2 quantiles of the resampled
    differences are returned as (lo, hi). Resamples with a perfect/zero
    record (no finite solution) are dropped; nan when either side has no
    games or every resample degenerated."""
    import numpy as np  # local: keep the module importable without numpy

    def implied_matrix(rows, rng):
        opps = np.array([o for o, _ in rows], dtype=float)
        wins = np.array([1.0 if w else 0.0 for _, w in rows])
        n = len(rows)
        idx = rng.integers(0, n, size=(reps, n))
        o = opps[idx]
        w = wins[idx].sum(axis=1)
        lo = np.full(reps, 600.0)
        hi = np.full(reps, 2400.0)
        for _ in range(60):
            mid = (lo + hi) / 2
            expected = (1.0 / (1.0 + 10 ** ((o - mid[:, None]) / 400.0))).sum(axis=1)
            below = expected < w
            lo = np.where(below, mid, lo)
            hi = np.where(below, hi, mid)
        r = (lo + hi) / 2
        ok = (w > 0) & (w < n)
        return np.where(ok, r, np.nan)

    if not rows_a or not rows_b:
        return float("nan"), float("nan")
    rng = np.random.default_rng(seed)
    diffs = implied_matrix(rows_a, rng) - implied_matrix(rows_b, rng)
    diffs = diffs[~np.isnan(diffs)]
    if diffs.size == 0:
        return float("nan"), float("nan")
    tail = (1 - level) / 2
    return (float(np.quantile(diffs, tail)), float(np.quantile(diffs, 1 - tail)))


def paired_bootstrap(sess_a, sess_b, reps=2000, seed=1, clip=True, level=0.95):
    """bootstrap_diff_ci over the two sessions' (clipped) rated games."""
    ga, gb = sess_a.games(), sess_b.games()
    if clip:
        ga, gb = clip_to_overlap(ga, gb)
    return bootstrap_diff_ci(rated_rows(sess_a, ga), rated_rows(sess_b, gb),
                             reps=reps, seed=seed, level=level)


def paired_difference(sess_a, sess_b, clip=True):
    """Drift-free build comparison: implied-strength difference of two
    sessions played in the SAME time window on two accounts. Both sides are
    clipped to the overlapping battle-id window (see clip_to_overlap).
    Returns (diff, sd, z, p, detail_a, detail_b). The normal-theory sd/p
    here assume the two implied strengths are independent and normal;
    paired_bootstrap() gives the distribution-free interval."""
    ga, gb = sess_a.games(), sess_b.games()
    if clip:
        ga, gb = clip_to_overlap(ga, gb)
    a = sess_a.implied_strength(ga)
    b = sess_b.implied_strength(gb)
    diff = a[0] - b[0]
    sd = math.sqrt(a[1] ** 2 + b[1] ** 2)
    z = diff / sd if sd else float("nan")
    p = 2 * (1 - 0.5 * (1 + math.erf(abs(z) / math.sqrt(2))))
    return diff, sd, z, p, a, b
