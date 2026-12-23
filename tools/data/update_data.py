#!/usr/bin/env python3
"""Refresh the game data in data/ from Showdown and pkmn.

    python tools/data/update_data.py

Randbats sets change whenever Showdown updates, so re-run this about once a
month; the bot warns at startup when gen9randombattle.json is over 45 days
old. That file is MERGED by merge_randbats.py from Showdown's own sets.json
(levels, roles, movepools, abilities, tera) and pkmn's mirror (per-role item
lists, evs/ivs, which sets.json lacks).

Everything is downloaded and validated before any file in data/ is replaced.
"""
import json
import re
import subprocess
import sys
import tempfile
import urllib.request
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
DATA = ROOT / "data"
PLAY = "https://play.pokemonshowdown.com/data/"
SETS = ("https://raw.githubusercontent.com/smogon/pokemon-showdown/master/"
        "data/random-battles/gen9/sets.json")
PKMN = "https://pkmn.github.io/randbats/data/gen9randombattle.json"

# Bare object keys, skipping over string literals so that ",word:" inside a
# description is never mistaken for a key.
BARE_KEY = re.compile(r'"(?:[^"\\]|\\.)*"|([{,])([A-Za-z0-9_]+)\s*:')


def fetch(url):
    print(f"downloading {url}", flush=True)
    req = urllib.request.Request(url, headers={"User-Agent": "randbats-data-updater"})
    with urllib.request.urlopen(req, timeout=60) as r:
        return r.read().decode("utf-8")


def js_to_json(text):
    """`exports.X = {...};` (machine-generated data, no functions) -> JSON."""
    body = text[text.index("{"):].rstrip().rstrip(";")
    return BARE_KEY.sub(
        lambda m: f'{m[1]}"{m[2]}":' if m[1] else m[0], body)


def main():
    out = {name: fetch(PLAY + name) for name in ("pokedex.json", "moves.json")}
    for name in ("items", "abilities"):
        out[f"{name}.json"] = js_to_json(fetch(PLAY + f"{name}.js"))
    for name, text in out.items():
        if len(json.loads(text)) < 100:
            sys.exit(f"{name}: suspiciously few entries; data/ left untouched")

    with tempfile.TemporaryDirectory(dir=DATA) as tmp:
        tmp = Path(tmp)
        (tmp / "sets.json").write_text(fetch(SETS), encoding="utf-8")
        (tmp / "pkmn.json").write_text(fetch(PKMN), encoding="utf-8")
        merged = tmp / "gen9randombattle.json"
        subprocess.run([sys.executable, str(Path(__file__).with_name("merge_randbats.py")),
                        "--sets", str(tmp / "sets.json"), "--pkmn", str(tmp / "pkmn.json"),
                        "--out", str(merged)], check=True)
        for name, text in out.items():
            (DATA / name).write_text(text, encoding="utf-8", newline="\n")
        merged.replace(DATA / merged.name)
    print("data/ refreshed")


if __name__ == "__main__":
    main()
