# Bot strategy notes (gen 9 random battles)

> **ARCHIVED 2026-08-27 (master plan Step 5). Historical: dated August
> 2026, pre-MCTS.** The current pipeline is `docs/pipeline.md`; what the
> model still does not do is `docs/known-gaps.md`; the lineage and
> measurements are `docs/history.md`. Paths below refer to the pre-split
> layout: the agent is now `src/bot/agent/smart_agent*.cpp` and the search
> `src/bot/search/`. The "Not yet implemented" list at the end is
> annotated: almost all of it shipped. The research sources and the
> high-ladder corpus takeaways are the part that still has value.

Distilled from primary sources, August 2026. This is the basis of `src/bot/agent/smart_agent.cpp`.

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

## Depth: the maximin search (src/bot/search/search.{h,cpp} + search_sim.cpp)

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

## High-elo research round 2 (implemented)

- **Root randomization**: the root decision samples among actions within 25 eval points of
  the maximin best (foul-play's band) — a crude mixed strategy so repeat opponents can't
  read and exploit a deterministic policy. Pure maximin is game-theoretically exploitable
  for simultaneous moves (foul-play's author abandoned it for MCTS for this reason).
- **Tera is a search action** with poke-engine's −75 opportunity cost in the evaluator
  (~0.54 of a full mon). The search derives "tera freely on the last mon" and "tera to
  convert the game-deciding KO" on its own; the old hard-coded rules are gone.
- **Eval corrections**: per-mon score clamped ≥0 before the alive bonus (otherwise the
  search avoids finishing off statused low-HP mons!); status–ability interactions (Guts
  burn = +50, Poison Heal +15); switch-in hazard costs now identical to the eval's math.
- **Faster wins preferred**: terminal nodes carry a depth bonus so won positions convert
  instead of dawdling into the timer.

## Format numbers worth remembering (research-verified, from the generator source)

- Items across all mons: Leftovers ~25%, **Heavy-Duty Boots 18.4%**, Life Orb 15%,
  any Choice item 15%, AV 5%. AV Pivot = always AV, never status moves, always has a
  pivot move. Wallbreakers can never have a Scarf. Trick/Switcheroo ⇒ Choice item.
- Boots concentrate exactly on Rock-weak mons (generator rule), so **SR average chip is
  only ~10%** while **Spikes hits ~69% of mons** for 12.5–25% — Spikes > SR in gen 9.
- **21% of species have exactly one possible tera type; 55.6% have ≤2** — precomputable
  from the randbats data. 74% of teras change typing (defensive); bulky roles tera
  defensively, offensive roles for STAB.
- Levels ARE the tier list (winrate-balanced monthly): L64-75 = the format's Ubers.
  Max one L100 per team; max 2 of any type; max 3 weak to any type; max 1 double-weak
  **per attacking type** (not one per team — corrected by
  `randbats-generation-rules.md`; `sampleHiddenTeam` implements the per-type rule).
- Only one SR setter and one Web setter per team — removing that mon ends the hazard.

## High-ladder corpus (Reddit research, top-50/#1 ladder players) — key takeaways

- **Ladder calibration** (#1 player): 1000–1600 = wild west; 1600–1900 = predictions start;
  1900–2300 = decided by positioning/sacking/hazard management; 2300+ = opponent modeling.
  Top players hold ~80% winrate; ~20% of games are unwinnable on matchup.
- **Tera discipline**: "the first one to tera often loses" (multiple 2000+ sources). Best use:
  after the opponent spends theirs, to stop or start a game-deciding sweep. Our −75 eval cost
  encodes this; consider penalizing early-game tera further.
- **Choice-lock caution**: never lock into the opponent's last unrevealed mon — it's likely
  their concealed setup wincon ("you're rolling the dice for a reverse-sweep", 2300 player).
- **Wincon doctrine**: the wincon is positional, not the "best mon"; identify BOTH sides'
  wincons, keep your check to theirs alive, hide yours (but not at all costs); you're never
  winning while they have unrevealed mons; endgames are usually a prepared 1v1, not a sweep.
- **Momentum framework** (2000+): get a 250+-Atk/SpA hitter in early and safely (pivot/
  immunity/double-switch); don't attack into walls early; don't set up early; don't save
  wallbreakers for late (they're fodder vs boosted threats); fast games → sack & revenge,
  slow games → switch freely.
- **Sacking is the 1900→2100 skill**: sack by role redundancy and worst speed tier; keep
  low-HP fast mons as one-use pivots; a KO you're unprepared to follow up can be bad.
- **Status is stronger in randbats than built formats** (clerics nearly extinct in gen 9);
  para is the premier status; burn physical attackers; toxic beats hidden bulky wincons.
- **Hazards vs momentum is genuinely contested at the top**: #1 player prefers +2 setup over
  conceding a hazard layer; web ≈ tspikes > spikes > SR in the Boots era.
- **Double-down rule**: after mutual KOs, send the mon whose weaknesses a teammate covers,
  else an already-revealed mon — never burn a fresh reveal.
- **Risk policy**: ahead = play safe, behind = raise variance, play to outs ("10% to win
  beats a certain loss 4 turns later"); never forfeit — early forfeits are free wins for
  opponents.

## Not yet implemented (as written in August 2026 — status annotated 2026-08-27)

- MCTS/DUCT or mixed-Nash root solve — DONE (MCTS-DUCT + RM+ root mix, fix28).
- Sampled opponent-set worlds with policy aggregation — DONE (K=8 worlds,
  weighted since Step 3B); count-weighted set predictions — PARTLY (per-role
  empirical ability table `data/gen9_role_abilities.json`; item/tera draws
  still uniform, docs/known-gaps.md).
- Reverse damage-calc set filtering; speed-range inference — OPEN (architecture
  Phase 2a); Scarf detection — DONE (turn-order read); Zoroark detection —
  by design via the Illusion world (docs/known-gaps.md); the 0.8/0.2 post-faint
  switch prior — superseded by the imitation prior + stay-streak (fix15).
- Item-priority-chain deduction — CLOSED (`role.items` is complete; the port
  was a measurement artifact, docs/history.md); opponent tera in the search —
  DONE for world 0 only (docs/known-gaps.md).
- Substitute/Leech Seed/confusion volatiles — DONE (Substitute with its own HP
  pool since Step 3C, Leech Seed, confusion timers; priced by the evaluator).
