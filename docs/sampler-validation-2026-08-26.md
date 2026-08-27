# Sampler validation — the opponent-model sampler vs the real generator

Step 3 (fix32) gate for the "Generator model" group of
docs/master-plan-2026-08-26.md: after porting the generator's moveset
builder (`teams.ts` `randomMoveset` / `cullMovePool` / `incompatibleMoves` /
`queryMoves` / `getMoveType` and every singles enforcement rule) into
`drawRoleMoves` (src/battle/opponent_model.cpp, `gen::Builder`), does the
bot draw the sets the generator draws?

## Method

- **Oracle**: `tools/gen_sample.js` runs the vendored server's generator
  (`ab/server/pokemon-showdown/dist`, the same build the pool A/B uses) for
  30,000 teams = 180,000 sets, keyed by (species id, role name):
  `archive/gen_sample-2026-08-26.json` (git-ignored, 21 MB, 78 s). The same
  run writes `data/gen9_role_abilities.json`, the empirical per-role
  ability marginal the dex now loads for every data role listing more than
  one ability (50 roles / 37 species; e.g. Kingdra Fast Bulky Setup: Sniper
  1.00, Swift Swim 0.00 — the generator only picks Swift Swim next to a rain
  setter).
- **Bot side**: `tools/sampler_check.cpp` (`build/release/sampler-check
  data archive/gen_sample-2026-08-26.json 200 out.json`) draws 200 sets per
  (species, role name) from `battle::sampleRoleSet` — a fresh team, the tera
  type uniform over the role's list, a species with two same-named sets
  drawing each uniformly as the generator does — for every role with >= 100
  generator sets, and scores:
  1. **impossible sets**: a drawn set containing a move *pair* the generator
     never produced for that role (a legal pair appears in ~(4/n)² of
     sets, so with >= 100 samples an unseen pair is a missing cull), plus the
     M9 named predicates (double physical setup, Tera Blast user without a
     setup move, no STAB attack outside Bulky Support, setup + hazard,
     setup + pivot, Rest without Sleep Talk) wherever the generator's own
     sample never shows that predicate for the role;
  2. **move-frequency deviation**: per role, max over moves of
     |P_bot(move) − P_gen(move)|, summarized over roles;
  3. **ability-frequency deviation**, the same way.
- Roles whose generator sets carry a move outside the data file's pool are
  counted and not scored: the bot's `gen9randombattle.json` is rebuilt from
  Showdown's *upstream* `sets.json`, the server uses its own vendored copy.

## Results (2026-08-26, HEAD of step3/evidence)

```
roles checked 736 (skipped 228: < 100 generator sets or no data; 1 data-pool mismatches)
sets drawn 147200 (200 per role)
impossible sets: 8 (0.005%) - unseen pairs 8
move-frequency max deviation per role:    median 0.019  p90 0.104  max 0.214
ability-frequency max deviation per role: median 0.000  p90 0.000  max 0.078
```

Before the port (the audit's M9 numbers on the old `drawRoleMoves`): 64% of
Charizard Setup Sweeper worlds carried DD **and** SD, 22% of Tera-Blast-user
worlds lacked the setup move, 5.8% of non-Bulky-Support worlds had no STAB
attack, setup+hazard / double-setup / Rest-without-Sleep-Talk at ~1% each.
After: **zero** named-predicate violations; the 8 remaining "impossible"
sets are one pair — Raichu Fast Support `focusblast + voltswitch` (110
generator sets, both moves at ~20%, so ~4 co-occurrences expected: the
oracle is at its noise floor there; no `teams.ts` rule forbids the pair).

The one data-pool mismatch is Zamazenta Bulky Setup (the server's sets.json
has Heavy Slam, upstream's does not) — a data-refresh item, not a sampler
one.

Where the move frequencies still differ (the p90 tail, 0.10-0.21), every
top case is a **team effect** the single-set oracle cannot condition on:
Defog / Rapid Spin on Bulky Support and Stealth Rock on Fast Support are
enforced only when the rest of the team lacks them (Weezing-Galar Defog
0.21, Donphan / Iron Treads / Sandslash / Komala / Tentacruel / Hitmontop /
Avalugg Rapid Spin 0.16-0.20, Garchomp Stealth Rock 0.16, Mandibuzz Defog
0.17), and Will-O-Wisp / Iron Head / U-turn fills that shift with them.
The bot's draw for a hidden slot *does* condition on the revealed + already
sampled teammates (`TeamDetails`), so in play the frequencies sit closer
than this fresh-team measurement.

Ability frequencies match by construction (the table is the sample's
marginal); the 0.078 max is a role with a 100-sample denominator on both
sides.

## What this does and does not validate

- Validates: the pair table, the enforcement chain and the MOVE_PAIRS fill
  for gen 9 singles, and the ability marginal. Doubles rules are not ported
  (never generated in gen9randombattle).
- Does not validate the *item* draw (uniform over the role's list; the
  generator's `getItem` chain is deterministic given moves/ability — the
  "role.items IS complete" measurement stands, the within-list weighting is
  open), the tera draw (uniform, as the generator's), or the team-level
  constraints of `sampleHiddenTeam` (unit-checked in tests/agent_test.cpp:
  one L100, <= 1 double-weak per type, Illumise/Volbeat, web setters,
  Ogerpon as Tera Blast user, family weights).

## Re-running

```
node tools/gen_sample.js 30000 archive/gen_sample-<date>.json data/gen9_role_abilities.json
cmake --build build/release --target sampler-check
build/release/sampler-check data archive/gen_sample-<date>.json 200 build/sampler_check.json
```

Regenerate the sample whenever `ab/server` or `data/gen9randombattle.json`
is refreshed; the ability table must come from the same server build as
the data file's sets.
