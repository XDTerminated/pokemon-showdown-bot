# -*- coding: utf-8 -*-
"""Builds data/gen9randombattle.json from two sources (master plan Step 0):

  * Showdown's own data/random-battles/gen9/sets.json — THE generator's
    input: level, roles, movepools, abilities, tera types. Duplicate role
    names (Forretress, Necrozma, Tatsugiri, ...) stay separate sets here;
    pkmn's mirror merges them into one role with a union movepool, which is
    where the 2026-08-26 mechanics audit's "6 extra movepools" came from.
  * pkmn's gen9randombattle.json — its empirical per-role ITEM lists (the
    generator's item rules are code, not data; pkmn's sample is verified
    complete 101/102, see CLAUDE.md) and its evs/ivs.

Output shape (read by src/data/dex.cpp): the pkmn shape, except that
"roles" is a LIST of {"role", "moves", "abilities", "teraTypes", "items",
"evs"?, "ivs"?} so duplicate role names survive. dex.cpp also still reads
the old object shape.

    python tools/data/merge_randbats.py --sets sets.json --pkmn pkmn.json \
        --out data/gen9randombattle.json
"""
import argparse
import io
import json
import re
import sys


def to_id(name):
    return re.sub(r"[^a-z0-9]", "", name.lower())


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--sets", required=True, help="Showdown sets.json")
    ap.add_argument("--pkmn", required=True, help="pkmn gen9randombattle.json")
    ap.add_argument("--out", required=True)
    args = ap.parse_args()

    with io.open(args.sets, encoding="utf-8") as f:
        sets = json.load(f)
    with io.open(args.pkmn, encoding="utf-8") as f:
        pkmn = json.load(f)
    pkmn_by_id = {to_id(k): (k, v) for k, v in pkmn.items()}

    out = {}
    missing_items = []
    for species_id, entry in sets.items():
        name, p = pkmn_by_id.get(species_id, (None, None))
        display = name or species_id
        roles = []
        for s in entry["sets"]:
            prole = (p or {}).get("roles", {}).get(s["role"]) if p else None
            role = {
                "role": s["role"],
                "moves": list(s["movepool"]),
                "abilities": list(s["abilities"]),
                "teraTypes": list(s["teraTypes"]),
            }
            if prole is not None and "items" in prole:
                role["items"] = list(prole["items"])  # [] = itemless set (Jumpluff)
            elif p is not None:
                role["items"] = list(p.get("items", []))
            else:
                role["items"] = []
                missing_items.append(f"{display}/{s['role']}")
            for k in ("evs", "ivs"):
                if prole and k in prole:
                    role[k] = dict(prole[k])
            roles.append(role)
        rec = {"level": entry["level"], "roles": roles}
        if p:
            rec["abilities"] = list(p.get("abilities", []))
            rec["items"] = list(p.get("items", []))
        out[display] = rec

    with io.open(args.out, "w", encoding="utf-8", newline="\n") as f:
        json.dump(out, f, ensure_ascii=False, separators=(",", ": "), indent=None)
        f.write("\n")

    n_roles = sum(len(r["roles"]) for r in out.values())
    print(f"{args.out}: {len(out)} species, {n_roles} roles "
          f"(sets.json {len(sets)}, pkmn {len(pkmn)})")
    only_pkmn = [k for k in pkmn_by_id if k not in sets]
    if only_pkmn:
        print(f"  pkmn-only species dropped: {only_pkmn}")
    if missing_items:
        print(f"  roles with no pkmn item list ({len(missing_items)}): "
              f"{missing_items[:10]}", file=sys.stderr)
    return 0


if __name__ == "__main__":
    sys.exit(main())
