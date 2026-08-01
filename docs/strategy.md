# Bot strategy notes (gen 9 random battles)

Distilled from primary sources, August 2026. This is the basis of `bot/smart_agent.cpp`.

## Sources

- **poke-env `SimpleHeuristicsPlayer`** (github.com/hsahovic/poke-env, `player/baselines.py`) —
  matchup formula, switch/setup/hazard gates and thresholds.
- **pmariglia's bots** (github.com/pmariglia/showdown historical "safest" mode; pmariglia/foul-play
  current MCTS bot) — maximin decision shape, set inference, reverse damage calc, the 0.75
  tie-break band, speed-range/Choice Scarf inference.
- **poke-engine** (github.com/pmariglia/poke-engine, `genx/evaluate.rs`) — the position-evaluator
  point values used as our exchange rates.
- **Smogon randbats guides** — "Random Battles Competitive Guide" (gen 8), "Random Battles for
  Dummies", "Randbats – How to Play from an Expert", and the randbats-format FAQ thread.
- **Showdown sim source + @smogon/calc** — exact damage/stat formulas (see `battle/calc.cpp`
  and `tests/calc_test.cpp` vectors).

## Format facts we exploit

- Spreads are uniform: **85 EVs / 31 IVs / neutral nature**; exceptions: 0 Atk on pure special
  sets, 0 Spe with Gyro Ball/Trick Room, and HP EVs stepped down on Stealth-Rock-weak mons
  without Boots/Leftovers/Life Orb/Regenerator/Magic Guard.
- **Levels are per-species** (strong mon = low level) and revealed exactly in `|switch|`.
- Every set is one of a few **published roles** (our `data/gen9randombattle.json`): filtering
  roles by revealed moves/item/ability/tera usually pins the whole set after 2 reveals.
- Items are near-deterministic per role (Choice users, Leftovers on bulky roles, Life Orb on
  fast attackers, **Heavy-Duty Boots on anything ≥2× Rock-weak**).
- No team preview: hide win conditions; scouting via pivots is valuable. PP-stalling never
  matters.

## Decision procedure (one ply)

1. **Guaranteed KO** (min roll ≥ their HP) while outspeeding or surviving their worst hit →
   take it, highest accuracy first.
2. Slower + they can KO us + we hold a **priority move that finishes** → priority.
3. **Switch out** when badly matched (poke-env: matchup < −2, or our key stat at −3) — but only
   into a bench mon with a positive matchup that survives entry (incl. hazard chip), never
   twice in a row (anti-ping-pong hysteresis).
4. **Hazards** while the opponent has ≥3 mons; **removal** when our side is contaminated.
5. **Setup** (net ≥+2 self-boost) only at full HP, favorable matchup, threat < 40%/turn.
6. **Recovery** below 55% when it net-gains against their expected damage.
7. **Status** when its point value (poke-engine: tox 30, brn 30 vs physical, par 40 vs faster
   opponents, slp 35) beats the best attack's value; typed immunities respected.
8. Otherwise **best damage** as % of remaining HP × accuracy, KO-probability bonus, ×0.3 risk
   discount on non-priority moves when we might die first; random pick among moves within 75%
   of the best score (masks the policy, breaks mirror loops).
9. **Tera** when it converts a non-KO into a guaranteed KO, and always on our last mon
   (an unused tera is worth zero; poke-engine prices tera at −75 points ≈ ¾ of a mon).

## Exchange rates (poke-engine evaluator, for future scoring work)

- Living mon = 30 + 100×HP%; a stat boost ≈ 30 (offense/speed) or 15 (defense) per stage.
- Hazards per exposed mon: SR −10, Spikes −7/layer, T-Spikes −7, Web −25.
- Status: freeze −40, toxic −30, sleep/para −25, burn −25×(physical moves), poison −10.
- ~200 evaluator points ≈ a won game (sigmoid 0.0125).

## Switching = the KO race

Voluntary switching is decided by expected turns-to-KO in both directions (opponent damage
is worst-case over their still-possible sets, items, and abilities): if we lose the race and
a bench mon — after paying expected entry damage plus hazard chip — clearly wins it, switch.
Anti-loop guards: never twice in a row, candidates arriving under 15% are rejected.

## Abilities / items the calculator models

- Immunities: Levitate, Flash Fire, Well-Baked Body, Water/Volt Absorb, Storm Drain,
  Lightning Rod, Motor Drive, Dry Skin, Sap Sipper, Wonder Guard, Air Balloon.
- Attack side: Huge/Pure Power, Guts (incl. burn-drop negation), Choice Band/Specs,
  Life Orb, Technician, Adaptability, Tinted Lens.
- Defense side: Fur Coat, Ice Scales, Thick Fat, Multiscale/Shadow Shield (full HP),
  Filter/Solid Rock/Prism Armor, Assault Vest, Eviolite (NFE check).
- Speed: Choice Scarf, weather abilities (Swift Swim etc.), Quick Feet, paralysis order.
- When the opponent's ability/item is unknown, our outgoing damage is pessimistic (min over
  their possibilities — "guaranteed KO" stays guaranteed) and their incoming damage is the
  worst case (max over offensive items/abilities).
- Move extras: secondary status chances (Scald burn etc.) scored as expected value, recoil
  penalized, drain credited, multi-hit expected hits (3.17 for 2-5) multiplied in.

## Depth: the maximin search (bot/search.{h,cpp})

The smart agent now looks ahead `search_depth` simulated turns (default 2, depth 3 runs in
~100ms). Each node resolves a full simultaneous turn: switches first (hazard chip applied),
moves in priority/speed order, expected damage rolls, faint cancels the queued move,
end-of-turn residuals (status chip, Leftovers), greedy replacements. Leaves are scored with
the poke-engine evaluator (per-mon 30+HP+item, boosts curve, status values, hazards per
exposed mon, screens, hidden-mon credit). Decision = maximin (our best worst-case), with
alpha cuts and top-K pruning at deeper plies. The exact guaranteed-KO and priority-finisher
overrides still run before the search. Status/hazard/setup/recovery moves are no longer
hard gates — the simulator plays them out and the evaluator prices them.

## Inference (opponent_model + battle_state)

- Role filtering by revealed moves/item/ability/tera (unchanged).
- **Choice lock**: known Choice item + last move used → their action set collapses to one.
- **Heavy-Duty Boots**: entering over our hazards without chip → Boots (barring Magic
  Guard); taking chip rules Boots out.
- **Ability reveals** from `|-immune|[from] ability:` (Volt Absorb etc.) and `|-ability|`;
  item reveals from `|-item|` including Frisk.
- Secondary-effect chances parsed exactly from Showdown's data, including multi-secondary
  moves, flinch chances, and stat-drop chances.

## Not yet implemented (next steps)

- Speed-range inference from turn order → Choice Scarf detection; reverse damage calc to
  pin sets; Zoroark detection.
- Count-weighted set predictions; pivot-move scouting bonus; win-condition concealment.
- Intimidate on-switch modeling; Serene Grace chance doubling; contact-punish abilities.
- Probabilistic branching in the simulator (secondary procs, damage-roll KO splits).
