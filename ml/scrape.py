#!/usr/bin/env python3
"""Training-data scraper for the Pokemon Showdown bot ML pipeline.

Collects PUBLIC gen9randombattle replays from high-rated players via the
replay.pokemonshowdown.com JSON API, for imitation learning.

Sources (both enabled by default):
  1. ladder  - top players from https://pokemonshowdown.com/ladder/<format>.json,
               then each player's public replays via search.json?user=<id>&format=<fmt>
  2. recent  - global recent-replay listing via search.json?format=<fmt>,
               filtered client-side on the listing's "rating" field.

Politeness: hard-limited to <= 2 requests/sec, retries with exponential backoff,
never re-fetches anything already downloaded or already rejected.

Resumable: replays land in ml/corpus/<id>.json, an append-only manifest.jsonl
records id/players/rating/turns/uploadtime, and rejected.jsonl records ids we
fetched (or decided against) so reruns skip them.

Usage:
    python scrape.py --min-rating 1500 --max-count 2000
    python scrape.py --stats          # print corpus stats / rating histogram
"""

from __future__ import annotations

import argparse
import json
import os
import re
import sys
import time
import urllib.error
import urllib.parse
import urllib.request

REPLAY_BASE = "https://replay.pokemonshowdown.com"
LADDER_URL = "https://pokemonshowdown.com/ladder/{fmt}.json"
USER_AGENT = "ps-bot-ml-scraper/0.1 (research corpus; polite: <=2 req/s)"
MIN_INTERVAL = 0.51  # seconds between requests -> < 2 req/s

HERE = os.path.dirname(os.path.abspath(__file__))


# ----------------------------------------------------------------------------
# Polite HTTP client
# ----------------------------------------------------------------------------

_last_request_time = 0.0


def _throttle() -> None:
    global _last_request_time
    wait = _last_request_time + MIN_INTERVAL - time.monotonic()
    if wait > 0:
        time.sleep(wait)
    _last_request_time = time.monotonic()


def fetch_json(url: str, retries: int = 5):
    """GET url, parse JSON. Returns None on 404. Retries w/ backoff on 429/5xx."""
    backoff = 2.0
    for attempt in range(retries):
        _throttle()
        req = urllib.request.Request(url, headers={"User-Agent": USER_AGENT})
        try:
            with urllib.request.urlopen(req, timeout=45) as resp:
                return json.loads(resp.read().decode("utf-8", "replace"))
        except urllib.error.HTTPError as e:
            if e.code == 404:
                return None
            if e.code in (429, 500, 502, 503, 504) and attempt < retries - 1:
                print(f"  HTTP {e.code} on {url}, backing off {backoff:.0f}s",
                      flush=True)
                time.sleep(backoff)
                backoff *= 2
                continue
            raise
        except (urllib.error.URLError, TimeoutError, json.JSONDecodeError) as e:
            if attempt < retries - 1:
                print(f"  {type(e).__name__} on {url}, backing off {backoff:.0f}s",
                      flush=True)
                time.sleep(backoff)
                backoff *= 2
                continue
            raise
    return None


# ----------------------------------------------------------------------------
# Search-listing pagination
# ----------------------------------------------------------------------------

def iter_search(params: dict, max_pages: int = 0):
    """Iterate search.json listings using `before=<uploadtime>` pagination.

    The `page=N` parameter silently caps out (returns [] past ~page 185 for
    format searches), so after the first page we paginate with
    `before=<last uploadtime>` which keeps working arbitrarily deep.
    Pages hold up to 51 items; a 51-item page means "more available".
    """
    before = None
    pages = 0
    while True:
        q = dict(params)
        if before is not None:
            q["before"] = before
        url = REPLAY_BASE + "/search.json?" + urllib.parse.urlencode(q)
        items = fetch_json(url)
        if not items:
            return
        for it in items:
            yield it
        pages += 1
        if len(items) < 51:
            return
        if max_pages and pages >= max_pages:
            return
        before = items[-1]["uploadtime"]


# ----------------------------------------------------------------------------
# Corpus state
# ----------------------------------------------------------------------------

class Corpus:
    def __init__(self, root: str):
        self.dir = os.path.join(root, "corpus")
        os.makedirs(self.dir, exist_ok=True)
        self.manifest_path = os.path.join(root, "manifest.jsonl")
        self.rejected_path = os.path.join(root, "rejected.jsonl")
        self.have: set[str] = set()
        self.rejected: set[str] = set()
        self._load()

    def _load(self) -> None:
        for path, target in ((self.manifest_path, self.have),
                             (self.rejected_path, self.rejected)):
            if not os.path.exists(path):
                continue
            with open(path, "r", encoding="utf-8") as f:
                for line in f:
                    line = line.strip()
                    if not line:
                        continue
                    try:
                        target.add(json.loads(line)["id"])
                    except (json.JSONDecodeError, KeyError):
                        pass
        # Trust manifest only if the file actually exists on disk.
        self.have = {i for i in self.have
                     if os.path.exists(os.path.join(self.dir, i + ".json"))}

    def seen(self, rid: str) -> bool:
        return rid in self.have or rid in self.rejected

    def save(self, replay: dict) -> dict:
        rid = replay["id"]
        with open(os.path.join(self.dir, rid + ".json"), "w",
                  encoding="utf-8") as f:
            json.dump(replay, f)
        log = replay.get("log", "")
        turns = max((int(t) for t in re.findall(r"\|turn\|(\d+)", log)),
                    default=0)
        entry = {
            "id": rid,
            "players": replay.get("players", []),
            "rating": replay.get("rating"),
            "turns": turns,
            "uploadtime": replay.get("uploadtime"),
            "format": replay.get("formatid", ""),
        }
        with open(self.manifest_path, "a", encoding="utf-8") as f:
            f.write(json.dumps(entry) + "\n")
        self.have.add(rid)
        return entry

    def reject(self, rid: str, reason: str, rating=None) -> None:
        with open(self.rejected_path, "a", encoding="utf-8") as f:
            f.write(json.dumps({"id": rid, "reason": reason,
                                "rating": rating}) + "\n")
        self.rejected.add(rid)


# ----------------------------------------------------------------------------
# Collection
# ----------------------------------------------------------------------------

def consider(corpus: Corpus, item: dict, min_rating: int) -> bool:
    """Given a search-listing item, download + store if it qualifies.

    Returns True if a new replay was added to the corpus.
    Listing `rating` was verified to equal the full replay's `rating`,
    so unrated / low-rated games are skipped without an extra request.
    """
    rid = item.get("id", "")
    if not rid or corpus.seen(rid):
        return False
    if item.get("private") or item.get("password"):
        return False
    rating = item.get("rating")
    if rating is None or rating < min_rating:
        return False  # cheap skip; not recorded (listing-only decision)
    replay = fetch_json(f"{REPLAY_BASE}/{rid}.json")
    if replay is None:
        corpus.reject(rid, "404", rating)
        return False
    if replay.get("private") or not replay.get("log"):
        corpus.reject(rid, "private-or-empty", rating)
        return False
    full_rating = replay.get("rating") or rating
    if full_rating < min_rating:
        corpus.reject(rid, "low-rating", full_rating)
        return False
    entry = corpus.save(replay)
    print(f"  + {rid}  rating={entry['rating']} turns={entry['turns']} "
          f"({len(corpus.have)} total)", flush=True)
    return True


def collect_from_ladder(corpus: Corpus, fmt: str, min_rating: int,
                        max_count: int, top_n: int,
                        pages_per_player: int) -> None:
    print(f"== Source: ladder top {top_n} players ==", flush=True)
    ladder = fetch_json(LADDER_URL.format(fmt=fmt))
    if not ladder or "toplist" not in ladder:
        print("  ladder fetch failed; skipping ladder source", flush=True)
        return
    players = [p for p in ladder["toplist"] if p.get("r", 0) >= min_rating]
    players = players[:top_n]
    print(f"  {len(players)} ladder players with Elo >= {min_rating}",
          flush=True)
    for i, p in enumerate(players):
        if len(corpus.have) >= max_count:
            return
        uid = p["userid"]
        added = 0
        for item in iter_search({"user": uid, "format": fmt},
                                max_pages=pages_per_player):
            if len(corpus.have) >= max_count:
                break
            if consider(corpus, item, min_rating):
                added += 1
        print(f"  [{i + 1}/{len(players)}] {uid} (elo {p['r']:.0f}): "
              f"+{added} replays ({len(corpus.have)} total)", flush=True)


def collect_from_recent(corpus: Corpus, fmt: str, min_rating: int,
                        max_count: int, max_pages: int) -> None:
    print(f"== Source: recent {fmt} replays (rating >= {min_rating}) ==",
          flush=True)
    scanned = 0
    for item in iter_search({"format": fmt}, max_pages=max_pages):
        if len(corpus.have) >= max_count:
            return
        scanned += 1
        consider(corpus, item, min_rating)
        if scanned % 500 == 0:
            print(f"  scanned {scanned} listings ({len(corpus.have)} total)",
                  flush=True)


# ----------------------------------------------------------------------------
# Stats
# ----------------------------------------------------------------------------

def print_stats(root: str) -> None:
    path = os.path.join(root, "manifest.jsonl")
    if not os.path.exists(path):
        print("no manifest.jsonl yet")
        return
    entries = {}
    with open(path, "r", encoding="utf-8") as f:
        for line in f:
            line = line.strip()
            if line:
                e = json.loads(line)
                entries[e["id"]] = e
    ratings = sorted(e["rating"] for e in entries.values() if e.get("rating"))
    turns = [e.get("turns", 0) for e in entries.values()]
    print(f"corpus size: {len(entries)} replays")
    if not ratings:
        return
    print(f"rating: min={ratings[0]} median={ratings[len(ratings) // 2]} "
          f"max={ratings[-1]}")
    print(f"turns:  mean={sum(turns) / len(turns):.1f} max={max(turns)}")
    print("rating histogram (bin=100):")
    lo = ratings[0] // 100 * 100
    hi = ratings[-1] // 100 * 100
    for b in range(lo, hi + 100, 100):
        n = sum(1 for r in ratings if b <= r < b + 100)
        bar = "#" * max(1, round(n / max(1, len(ratings)) * 200)) if n else ""
        print(f"  {b:>4}-{b + 99:<4} {n:>5}  {bar}")


# ----------------------------------------------------------------------------
# Main
# ----------------------------------------------------------------------------

def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--format", default="gen9randombattle")
    ap.add_argument("--min-rating", type=int, default=1500,
                    help="minimum battle rating to keep (default 1500)")
    ap.add_argument("--max-count", type=int, default=2000,
                    help="stop once the corpus holds this many replays")
    ap.add_argument("--ladder-top", type=int, default=200,
                    help="how many top ladder players to crawl (default 200)")
    ap.add_argument("--pages-per-player", type=int, default=4,
                    help="max search pages (51 listings each) per ladder "
                         "player (default 4)")
    ap.add_argument("--recent-pages", type=int, default=400,
                    help="max search pages to scan in the recent-replays "
                         "source (default 400; uses before= past page cap)")
    ap.add_argument("--sources", default="ladder,recent",
                    help="comma list from {ladder,recent} (default both)")
    ap.add_argument("--stats", action="store_true",
                    help="print corpus stats and exit")
    args = ap.parse_args()

    if args.stats:
        print_stats(HERE)
        return 0

    corpus = Corpus(HERE)
    print(f"resuming with {len(corpus.have)} replays already in corpus, "
          f"{len(corpus.rejected)} known-rejected", flush=True)

    sources = [s.strip() for s in args.sources.split(",") if s.strip()]
    t0 = time.monotonic()
    try:
        if "ladder" in sources and len(corpus.have) < args.max_count:
            collect_from_ladder(corpus, args.format, args.min_rating,
                                args.max_count, args.ladder_top,
                                args.pages_per_player)
        if "recent" in sources and len(corpus.have) < args.max_count:
            collect_from_recent(corpus, args.format, args.min_rating,
                                args.max_count, args.recent_pages)
    except KeyboardInterrupt:
        print("\ninterrupted; progress is saved, rerun to resume", flush=True)

    dt = time.monotonic() - t0
    print(f"\ndone in {dt / 60:.1f} min; corpus: {len(corpus.have)} replays",
          flush=True)
    print_stats(HERE)
    return 0


if __name__ == "__main__":
    sys.exit(main())
