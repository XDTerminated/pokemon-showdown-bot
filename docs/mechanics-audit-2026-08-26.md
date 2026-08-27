# Mechanics-fidelity audit — 2026-08-26

Question: is the game logic exact — move definitions and effects, items,
abilities, accuracy, stats/EVs/IVs/levels as randbats assigns them, the
damage calculator, the type chart? Ground truth throughout is the vendored
server (`ab/server/pokemon-showdown`, sim v0.11.11, 2026-08-02), which was
BUILT and EXECUTED for the checks: scripted diffs of every data field, 45
pinned-roll damage matchups through `dist/sim`, 30,000 generated teams
from the real generator, and a re-run of `sim-fidelity` over all 5,000
corpus replays. Five auditors, one lens each; ~110 probes against
`libbot_core.a`. CONFIRMED = executed; PLAUSIBLE = read only. Nothing in the
repo was changed. Scratchpad artifacts: `datadiff.js`, `gen-items.js`,
`data-audit-mismatches.txt`, `simcheck.js`, `calcprobe.cpp`, `fid_probe.cpp`
(+`fid_samples.csv`, 83k rows), `moveeffects/move_effect_table.md` (349
rows), `ability-item-audit.md` (262 rows), `gen_sample.js` + `gen_sample.json`,
`typediff.py`, `probe*.cpp`.

## Headline

**The foundations are exact.** Every field of moves.json (954 moves),
pokedex.json (1,517 species), items/abilities presence, and the 18×18 type
chart is byte-equivalent to the server; the stat formula and the damage
formula's core (base chain, weather, crit, 16-roll, STAB incl. all four
tera cases, type steps, burn, the three `chainModify` chains, `pokeRound`)
reproduce the server bit-for-bit (13/13 plain matchups matched min AND
max). Empirically, on the oracle-complete replay slice (all items/abilities
known, n=843) containment is 0.865 with median error 1.5pp; whole-corpus
envelope containment is **0.938** (README's 0.886 predates the fix30 calc
rewrite — it got better, not worse). Where inputs are known, the calc is
clean.

What is NOT exact is a set of **specific mechanics**, some in very common
matchups. Weighted by randbats set-slots: move *effects* are 78% MATCH /
19% PARTIAL / 2% UNMODELED / 0.2% WRONG; abilities 67% FULL / 17% PARTIAL /
2% WRONG / 15% UNMODELED; items 96% FULL. The gaps cluster in: (1) three
wrong-side/wrong-chain calc bugs, (2) a dead weather token, (3) reactive
abilities and the status orbs, (4) a handful of move effects the loader
never reads, (5) the world sampler building impossible sets.

## HIGH — wrong numbers in common matchups

**M1. Snow is dead at the root.** CONFIRMED. Gen 9 emits `|-weather|Snowscape`
(241 corpus replays; 13 legacy `Snow`); `battle_state.cpp:84` stores it
verbatim; calc/sim compare `"Snow"` (Weather Ball, Blizzard accuracy, Ice
Def 1.5×, Slush Rush, Aurora Veil legality, Ice Body). Snow set *inside* the
search writes `"Snow"` and works; observed snow does nothing. Probe:
Falinks CC vs Abomasnow in Snowscape — bot 260-308, server 174-206.
Abomasnow, Ninetales-A, Slowking(-G) Chilly Reception, Beartic, Veil setters.

**M2. Body Press runs the wrong modifier chain.** CONFIRMED. Server
(`battle-actions.ts:1695-1700`) takes Def + Def stages, then runs the
user's **Atk** chain (Choice Band, Guts, Huge Power, opposing Tablets) and
no Def-side modifiers. Bot (`calc.cpp:657-661`) does the opposite.
Corviknight@Band 76-90 vs bot 51-60; Fur Coat Persian-A 34-41 vs bot 68-80;
Eviolite Dusclops 60-71 vs bot 90-106; vs Chien-Pao (Sword of Ruin) 228-259
vs bot 176-208. Body Press n=1,430 in the corpus.

**M3. Foul Play takes the wrong side's modifiers.** CONFIRMED. Server:
target's raw Atk + target's stages, then the **user's** Atk chain. Bot
(`calc.cpp:640`) uses the target's items/abilities: target@Band 106-126 vs
bot 160-189; user@Band 160-189 vs bot 106-126; vs Azumarill Huge Power
30-36 vs bot 60-71. `tests/calc_test.cpp:875-885` is hand-reasoned and
**pins the wrong semantics** for both M2 and M3 — the fix must flip those
CHECKs.

**M4. Mold Breaker class blanks non-breakable abilities.** CONFIRMED.
`calc.cpp:508` clears the defender's ability wholesale; the server only
suppresses `breakable` ones. The four Ruin auras, Shadow Shield, Prism
Armor, Full Metal Body are not breakable. MB Iron Head vs Wo-Chien 67-79 vs
bot 90-106; MB Crunch vs Shadow Shield Lunala 104% vs 52% — a false gKO.
Excadrill/Haxorus/Tinkaton/Kyurem/Reshiram/Zekrom/Ogerpon-H vs the Treasures.

**M5. Flame Orb / Toxic Orb never fire.** CONFIRMED. Zero references in the
tree; `endOfTurn` has no orb branch. Facade unburned 9.7-11.5% vs burned+
Guts 28.8-34.0%. 12 sets (Ursaluna, Conkeldurr, Hariyama, Heracross,
Luxray, Squawkabilly×2, Gliscor Poison Heal): a fresh orb mon's threat is a
third of reality until the `|-status|` line, and in-tree any bench orb mon
never gets its status for the whole horizon.

**M6. Recoil and drain use the uncapped roll** (also in the state audit as
S3). CONFIRMED. ~205 sets. Brave Bird into a 3% Blissey: server ~2%
recoil, sim 56%; Drain Punch KO heals 80% instead of ~3%.

**M7. Self stat changes apply on miss / into Protect / into immune.**
CONFIRMED. `search_sim.cpp:847` gates on `actChance >= 0.5` only. ~280
set-slots (Close Combat 105, Draco Meteor 40, Superpower 20, Leaf Storm 17,
Overheat 11…); Contrary users gain +2 on a Protected Leaf Storm.

**M8. Substitute has no HP pool.** CONFIRMED (state audit S2 plus): each
hit compares against a fresh 25 (three 13% hits never break it; a 60% hit
leaks 35% to HP); Knock Off removes the item and Rocky Helmet/Rough Skin
fire through a sub; Trick swaps through a sub. 42 sets.

**M9. The world sampler builds impossible sets.** CONFIRMED on 24,000
sampled mons vs 180,000 generated: `drawRoleMoves` has none of the
generator's `cullMovePool` incompatibilities or enforcement — 64% of
Charizard Setup Sweeper worlds carry DD **and** SD (generator: never,
always EQ+Flare Blitz+Outrage); 22% of Tera-Blast-user worlds lack the
setup move the generator always gives; 5.8% of non-Bulky-Support worlds
have no STAB attack; setup+hazard / double-setup / Rest-without-Sleep-Talk
at ~1% each. These feed the K=8 worlds, the prior, and the threat helpers.

## MEDIUM

**Calc / stats**
- Randbats **0 Atk EV+IV** (31.4% of sets — every set without a physical
  attack) and **0 Spe** (Trick Room: Calyrex-Ice, Slowbro-G, Rabsca) not
  applied by `estimateRandbatsStats`; the data file already carries
  `evs`/`ivs` per role and `RandbatsRole` drops them. Blissey Atk 66 vs
  true 22; Foul Play into any special attacker over-priced ~15-20%;
  Calyrex-Ice Spe 114 vs 77. HP step-down (3.7% of sets) is ±1-2 HP — leave.
- **Sacred Sword `ignoreDefensive`** unmodeled (Chien-Pao×2, Gallade×2,
  Samurott×3): vs +6 Def 8.7% instead of 33.9%. Sunsteel/Moongeist/Photon
  Geyser `ignoreAbility` likewise (Necrozma family, 12 sets).
- **Punk Rock** offensive 1.3× on sound missing (Toxtricity Boomburst
  199-235 vs bot 153-181); **Supreme Overlord** 1+0.1·fallen missing
  (Kingambit, replay: predicted 22-26, actual 36); **Analytic** 1.3× when
  moving last (Magnezone, effectively always-on); **Charge/Electromorphosis**
  2× (Bellibolt — 7 of the worst-40 replay misses); **Flash Fire's**
  boosted state; Protean/Libero first-move STAB is in the sim but NOT the
  calc, so root threat/gKO under-prices a fresh Greninja/Meowscarada by 1.5×.
- **Tera Shell never fires from the predicted ability**: `predictSet`
  gives `terashift`, calc keys on `terashell` → a gKO into a fresh
  Terapagos-Terastal is overstated 4×. **Ice Face** (Eiscue) unmodeled —
  first physical hit free. Both are false-"guaranteed" paths.
- `sim_fidelity.cpp` never sets `itemGone`/`boosterActivated`/`disguiseBusted`,
  so the tool mis-scores every post-Booster Acrobatics and Mimikyu-Busted
  as calc bugs (Acrobatics miss rate 95.7% → 62.1% with one line).

**Move effects (loader + sim)**
- Loader never reads top-level `selfBoost` → **Scale Shot** (+1 Spe/−1 Def,
  11 Loaded Dice setup sweepers) and Clanging Scales are plain damage;
  `self.chance` ignored → **Diamond Storm** +2 Def treated as 100%;
  sub-100% self-boost secondaries dropped → **Fiery Dance** 50% +1 SpA
  (Volcarona), Meteor Mash; `secondary.volatileStatus` read only for flinch
  → **confusion never inflicted** (Hurricane 30% ×26 sets, Dynamic Punch
  100%, Water Pulse); Dire Claw / Tri Attack statuses never inflict.
- **Psychic Noise heal block** unmodeled (26 bulky Psychic sets) — walls
  Recover through it. **Outrage/Petal Dance lock + fatigue confusion**
  unmodeled (28 sets) — Dragon sweepers priced as a free 120 BP click.
- **Roar/Whirlwind blocked by Protect** (they have no `protect` flag) —
  WRONG, 15 sets. **`cantusetwice`** (Gigaton Hammer, Blood Moon) unmodeled
  — Ursaluna-BM spams 140 BP every turn. **Meteor Beam** fires instantly
  every turn with +1 SpA each time and Power Herb is never consumed.
- **Magic Bounce** unmodeled (Hatterene, Espeon): the sim lays SR/T-Wave/
  Spore into them and gets the benefit.
- Screens-breakers (Psychic Fangs 13, Brick Break, Raging Bull), Ice
  Spinner terrain removal, Ceaseless Edge/Stone Axe hazard-on-hit — all
  `onAfterHit` effects missing. Encore's same-turn override (faster
  Encore replaces the target's move THIS turn) missing; Taunt +1 duration
  when the target already moved; Protect fails when the user acts last
  (server `!queue.willAct()`) — the sim instead advances the chain on a
  Protect-into-switch.
- Priced at **zero damage**: Beat Up, Endeavor, Mirror Coat. Flat BP where
  the server scales: **Rage Fist** (Annihilape, 50 flat vs 50+50/hit taken —
  the largest single callback gap by threat weight), Stomping Tantrum,
  Temper Flare, Lash Out, Payback, Avalanche, Fickle Beam.
- Revival Blessing heals the USER 50% (flags.heal) — WRONG. Take Heart
  no-op. Rest under Electric/Misty terrain succeeds. HJK crash into an
  immune target priced at 1−acc instead of certain. Fire hits don't thaw.
  Heat/Damp Rock ignored (5 vs 8).

**Abilities / items (sim)**
- Contact/on-hit status absent: Flame Body (10), Static (6), Toxic Chain
  (6, NOT contact-gated), Poison Touch (6), Effect Spore — 29 sets; 0/200
  sampled burns from Flame Body.
- On-hit boosts absent: **Justified** (9 sets — a free stage per Knock Off,
  the format's most-clicked move), Stamina (Archaludon Body Press), Weak
  Armor, Thermal Exchange's +1, Water Compaction, Rattled, Anger Shell/Berserk.
- Absorb abilities: immunity modeled, **payoff not** (Water/Volt Absorb 1/4
  heal, Sap Sipper/Lightning Rod/Storm Drain/Motor Drive/Well-Baked
  Body/Wind Rider boosts, Earth Eater, Dry Skin) — 61 sets.
- **Trapping** (Magnet Pull 4, Arena Trap 2, Shadow Tag 2): the root reads
  the request's `trapped` flag correctly, but `legalActionsFor` generates
  switch rows for our Steel vs Magnezone in every tree, and their switches
  are free when OUR trapper is active.
- Unburden 2× Spe after item loss missing (Hawlucha/Sneasler carry White
  Herb precisely to pop it); Truant attacks every turn (Slaking); Dauntless
  Shield/Intrepid Sword re-fire on every entry (Zacian at +3 after three
  pivots); Soul-Heart (+1 on any faint), Battle Bond; Harvest; Slow Start
  not turn-limited and no Spe halving; Embody Aspect absent on all Ogerpon;
  Air Balloon not popped by sub damage; Sheer Force still grants folded
  self-boosts; Foul Play into Unaware zeroes the wrong side's boosts.

**Generator model**
- Species prior: the generator weights families by `min(ceil(formes/3),3)`
  — Arceus 3×, Rotom/Ogerpon/Oricorio/Tauros 2× — the bot samples 1×.
- Ability prior uniform where the generator is ~deterministic (31
  species-roles: Golduck Cloud Nine 99%, Excadrill Mold Breaker ~100%,
  Kingdra Sniper ~100%). A per-role empirical table from the 30k sample
  replaces the uniform draw with no porting risk.
- `data/gen9randombattle.json` (2026-08-01) is stale vs both the vendored
  server and today's upstream: 6 levels (Electrode, Stantler, Magnezone,
  Archaludon, Avalugg-H, Oinkologne-F) and 6 movepools (all extra moves
  from pkmn's merging of duplicate role names). Nothing runs
  `update-data.ps1` or checks age; typechart.json is hand-written and not
  fetched at all (it is correct today).
- Team constraints missing in `sampleHiddenTeam`: ≤1 double-weak per type,
  Freeze-Dry ≤4, Dry Skin/Fluffy as Fire-weak, one level-100, spikes/
  tspikes/removal/screens/heal-bell exclusivity, Ogerpon/Terapagos as
  Tera Blast users. Each small.
- `isSetupMoveId` includes `meteorbeam`/`geomancy`/`amnesia` which are not
  in the generator's SETUP — a Setup-role world can be "satisfied" by Meteor
  Beam and skip the real setup move.

## LOW

Tera 60-BP floor exemption rules differ from the sim's (bp 0/150 callbacks
only); paralysis applied after the speed chain instead of before (±1 on
ties); Jumpluff itemless set priced as "unknown item" (Acrobatics 55 vs
110); Roost on pure Flying → typeless instead of Normal; Aura Wheel /
Tera Starstorm / Double Shock typing; Stellar STAB (Terapagos only);
evasion/accuracy stages (no users in pool); Gravity; random crits and
high-crit-ratio moves (Stone Edge ×72 sets, ~6% expected damage) — by
design; Sleep Talk callee under Pressure −1 PP; Curse's target field makes
Good-as-Gold blank it (no Ghost Curse user in pool).

## Verified exact (so it is not re-audited)

moves.json / pokedex.json / items / abilities / 18×18 chart vs server: 0
diffs; stat formula 19/19 species; base-damage chain, weather, crit, roll,
STAB (all tera cases incl. Adaptability 2.25), type steps, burn/Guts/
Facade, `chainModify`/`modify` rounding, Knock Off gating, Life Orb 5324,
Multiscale/Sash/Sturdy first-hit, Freeze-Dry, Hydro Steam, Expert Belt,
Tinted Lens, screens, Ruin auras, Paradox stat pick, Booster, Intimidate's
full reaction list, Unaware both sides, Good as Gold vs hazards, Prankster
vs Dark, Dazzling class, Psychic Terrain, Regenerator, Speed Boost timing,
Eviolite `nfe` for all 20 holders, item-list coverage 99.64% of 180k
generated sets, tera-type lists, ability lists, Protect's 1/3ⁿ chain and
act-conditioning, Sucker Punch/Thunderclap, Fake Out/First Impression,
every recovery fraction (Synthesis-class, Shore Up, Strength Sap, Pain
Split, Wish timing), Rest = 2 lost turns, inflicted sleep 1-3, Belly Drum/
Fillet Away/Clangorous Soul, hazards (all four, Poison absorb, Boots),
Defog/Tidy Up/Court Change/Rapid Spin, screens 5/8, Tailwind 4, Trick Room
5, Leech Seed, Yawn, Salt Cure, Thunder Wave immunities + absorbers, Toxic
from Poison, Body Press/Foul Play/Psyshock stat *sources* (the chains are
M2/M3), Stored Power, Tera Blast, weight/HP/weather callbacks, Triple Axel,
Population Bomb, pivots, Dragon Tail sub-block, Explosion/Healing Wish
order, recharge, all priorities in the pool.

## Fix order (effort × weighted error)

1. **One-liners in calc/sim**: `Snowscape`→`Snow` at ingestion (M1); cap
   recoil/drain at HP lost (M6); hit-gate self boosts (M7); orbs in
   `endOfTurn` (M5); `breaksMold` allow-list (M4); `terashift`→`terashell`
   alias; Punk Rock offense; Unburden speed; Roar/Whirlwind Protect gate;
   `cantusetwice` in `legalActionsFor`.
2. **Body Press / Foul Play chains** (M2, M3) + flip the three wrong
   `calc_test` CHECKs; Sacred Sword `ignoreDefensive`; Supreme Overlord from
   the faint count; Analytic via a `movesLast` context flag.
3. **Loader**: read `selfBoost.boosts`, honour `self.chance`, keep sub-100%
   self-boost secondaries, read `secondary.volatileStatus: confusion`,
   load `reflectable`/`cantusetwice`/`ignoreDefensive`/`ignoreAbility`
   flags and `evs`/`ivs` per role; apply the 0-Atk/0-Spe rules in
   `estimateRandbatsStats`.
4. **Sim volatiles** on the `encoreTurns` template: Substitute HP (M8),
   Heal Block, `lockedmove` (Outrage), Throat Chop; contact/on-hit status
   and on-hit boost abilities at the existing hit-reaction hook; absorb
   payoffs; Magic Bounce veto; Ice Face like Disguise; once-per-battle
   guards for Dauntless Shield/Intrepid Sword; Truant parity; trapping in
   `legalActionsFor`.
5. **Generator model**: port `cullMovePool`'s pair table + STAB/coverage/
   Tera-Blast-user-setup enforcement into `drawRoleMoves` (M9); family
   weights; per-role empirical ability frequencies from `gen_sample.json`;
   refresh `gen9randombattle.json` from the in-tree `sets.json` (keeping
   the empirical item lists) on a schedule.
6. Tool: `sim_fidelity` sets `itemGone`/`boosterActivated`/`disguiseBusted`
   like `opponentCombatant`; add the oracle-complete slice as the headline.

Gate: every item is decision logic → mutation-test per CLAUDE.md (the
probe files give before/after checks), all 9 suites + `sim-fidelity` re-run
(expect the oracle-complete slice to move from 0.865 toward the envelope),
pool leg, then the paired protocol together with the state-audit fixes.
