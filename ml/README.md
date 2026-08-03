# ML training-data scraper

Collects a corpus of **public, high-rated `gen9randombattle` replays** from
Pokémon Showdown for imitation learning.

## Usage

```
python ml/scrape.py --min-rating 1500 --max-count 2000
python ml/scrape.py --stats            # corpus stats + rating histogram
```

Options:

| flag | default | meaning |
|---|---|---|
| `--format` | `gen9randombattle` | Showdown format id |
| `--min-rating` | `1500` | keep only replays whose battle rating ≥ this |
| `--max-count` | `2000` | stop once the corpus holds this many replays |
| `--ladder-top` | `200` | how many top-ladder players to crawl |
| `--pages-per-player` | `4` | listing pages (51 items each) per ladder player |
| `--recent-pages` | `400` | listing pages to scan in the recent-replays sweep |
| `--sources` | `ladder,recent` | which sources to use |

The scraper is **resumable**: replays are written to `ml/corpus/<id>.json`
(the full replay JSON, including `log` and `inputlog`), an append-only
`ml/manifest.jsonl` records `id / players / rating / turns / uploadtime /
format`, and `ml/rejected.jsonl` records ids that were fetched but discarded
(404, private, below rating cutoff) so reruns never re-request them.
Already-downloaded ids are skipped on rerun.

Politeness: a hard throttle keeps requests below 2/sec, and transient errors
(429/5xx/network) are retried with exponential backoff (2s → 32s, 5 tries).

## API endpoints (verified 2026-08-02)

### Working

- `https://replay.pokemonshowdown.com/search.json?format=gen9randombattle`
  — recent public replays, newest first. Returns up to **51** items per page
  (51 items = "more pages exist"; a display page is 50). Each item:
  `uploadtime, id, format, players, rating, private, password`. `rating` is
  present for rated battles, `null` otherwise, and **exactly matches the
  `rating` field of the full replay JSON** (verified on multiple ids), so
  client-side rating filtering on listings is reliable and saves a fetch per
  rejected replay.
- `...&page=N` — works, but **silently caps out**: for the format search it
  returned 51 items through page ~100 and empty `[]` at page 200+ (the
  backing window is roughly 185 pages / ~9.4k most-recent replays).
- `...&before=<uploadtime>` — the pagination workaround: returns items with
  `uploadtime` strictly less than the given value and keeps working
  arbitrarily deep. `scrape.py` uses `before=` exclusively (seeded from the
  last item of each page) instead of `page=`.
- `https://replay.pokemonshowdown.com/search.json?user=<userid>&format=<fmt>`
  — a player's public replays, optionally format-filtered. Same shape and
  same `before=` pagination. `<userid>` is the lowercased, alphanumeric id.
- `https://replay.pokemonshowdown.com/<id>.json` — full replay when public:
  `id, format, formatid, players, log, inputlog, uploadtime, views, rating,
  private, password`. `inputlog` (the raw player choices — the imitation
  target) is included for public replays.
- `https://pokemonshowdown.com/ladder/gen9randombattle.json` — top-500
  ladder as `{formatid, format, toplist: [{userid, username, w, l, t, gxe,
  r, rd, ...}]}` where `r` is Elo. This is the seed list for the ladder
  source.
- `https://pokemonshowdown.com/ladder/gen9randombattle` (HTML) — also works
  (usernames are extractable), but the `.json` variant makes it unnecessary.

### Failed / dead ends

- `https://play.pokemonshowdown.com/ladder/gen9randombattle.json` — 404
  (the ladder JSON lives on `pokemonshowdown.com`, not `play.`).
- `search.json?format=...&page=200` — returns `[]`, not an error; deep
  history is only reachable via `before=`.
- There is no server-side rating filter/sort on `search.json`; filtering is
  client-side on the listing `rating` field.

## Collection strategy

1. **Ladder source** — fetch the top-500 ladder, take the top `--ladder-top`
   players (all ≥ min rating), and walk each player's `gen9randombattle`
   replay listing (up to `--pages-per-player` pages). High-Elo players'
   rated games are almost all ≥ 1500, so hit rate is high and the corpus
   skews toward the 1600+ target.
2. **Recent sweep** — walk the global recent listing with `before=`
   pagination, keeping rated games ≥ min rating, until `--max-count`.

Both players of a battle may be crawled, so ids are deduped globally.

## Corpus layout

```
ml/
  scrape.py
  manifest.jsonl        # one line per stored replay
  rejected.jsonl        # fetched-but-discarded ids (never re-requested)
  corpus/<id>.json      # full replay JSON incl. log + inputlog
```

The corpus is intentionally **not committed** (large, regenerable).
