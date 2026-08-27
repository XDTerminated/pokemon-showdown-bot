# Measurement infrastructure — Step 8 readout (2026-08-27)

What master plan Step 8 (architecture review F9 / Phase 4) built, and the
numbers it produced on its first runs. Branch `step8/measurement` on top of
main c34446c (fix31). All builds warning-free, ctest 10/10 (the new
`selfplay-smoke` included), golden dump byte-identical after the
`golden_positions.h` refactor.

## 1. selfplay — the full-game driver (`tools/selfplay.cpp`)

- Teams: `battle::sampleHiddenTeam({}, 6)` — the world sampler's port of
  the generator's team rules (main has no separate generator port; the M9
  port lives on the step3/evidence WIP branch and can be swapped in later).
- Each side's agent sees a synthetic |request| for its own team and a
  synthetic protocol stream for the opponent (own BattleState, own world
  sampling, own search) — no oracle knowledge. Turns run through
  `simulateTurn` in sampled mode; post-faint and pivot replacements are
  the agent's forced-switch pick (the simulator's greedy arrival is undone
  from the pre-turn copy and overridden through `applyTurnPrelude`).
- Deterministic under (seed, iterations > 0) regardless of `--threads`.

Measured (8-CPU box, a pool gauntlet sharing the CPU):

| setting | result | throughput |
|---|---|---|
| `--quick` (3 games, 50 iters, 2 worlds, 2 threads) | OK | 2.2-3 s (18 s under heavy contention) |
| mcts vs random, 12 games, 60 iters | 11-1 / 0-12 (side-swapped) | 190 games/min (random side is free) |
| mcts vs mcts, 100 games, 100 iters x 2 worlds, 4 threads, seed 7 | **46-54** (p = 0.48: no side bias) | **22.3 games/min**, 21 decisions/s |

So 1,000 mcts-vs-mcts games at 100 iterations x 2 worlds take ~45 min on
4 contended threads (~20-25 min on 8 idle threads); at the production
budget it would be a multi-day run — the driver is a REGRESSION gate at
reduced budgets, as the plan says, not a strength measurement. It cannot
see the exploitability axis (fix28 read even in pool and +57 on ladder),
and it inherits every simulator gap: a change that fixes the model can
read as a loss here. Known driver artifacts: greedy-then-overridden
replacements (an overridden Intimidate / weather entry still happened),
approximated item reveals (Leftovers / Life Orb / Air Balloon announce,
the rest stay hidden until consumed), leads enter without entry effects.

## 2. turn-fidelity — the first turn-MODEL measurement (`tools/turn_fidelity.cpp`)

5000-replay corpus (`ml/corpus`, rating >= 1500), items/abilities
oracle-filled from the whole replay, ~5 min for the corpus:

- 137,096 turns; **125,610 reconstructible (91.6%)**. Skipped: in-turn
  switches (pivot / Eject / Emergency Exit) 5.5%, Illusion / Transform /
  forme change 1.0%, drags 0.7%, two clicks on one side (Dancer /
  Instruct) 0.6%, [from]-sourced continuations 0.4%.
- **77.2% of reconstructed turns are exact on every field** (all-known
  item+ability slice: 70.2% of 3,007 turns — small because logs rarely
  reveal both).

| field | checked | mismatch |
|---|---|---|
| hp (active / arrival, ±1pp) | 212,402 | **6.94%** |
| boosts | 212,349 | 3.56% |
| weather | 125,610 | 2.04% |
| status | 212,402 | 1.56% |
| faint | 251,197 | 1.35% |
| terrain | 125,610 | 1.25% |
| volatiles (sub / seed / confusion) | 212,349 | 0.35% |
| hazards | 251,220 | 0.20% |
| screens | 251,220 | 0.16% |

Because the damage of every hit is forced from the log, the HP number is
the residual/recovery/recoil/entry model, not the calc. Top HP causes by
click pair: `no-click / no-click` (622: turns with no click on either
side — delayed moves landing, recharge, charge turns; the sim's
Future Sight / Wish timing), `switch / switch` (369) and `switch / X`
(the arrival's entry HP — hazard rounding and entry effects; the
outgoing mon is not compared, its benched HP is invisible in the log),
`Scald` (burn secondary, EV-smeared in forced mode), `Knock Off` (item
removal + the 1.5x), `Protect` chains. Status: Scald / Body Slam / Sludge
Bomb secondaries (forced mode does not enumerate secondaries). Boosts:
`switch / switch` (Intimidate order on a double switch), Moonblast /
Shadow Ball drops, Strength Sap. Faint: Substitute lines (S2, sub HP —
being fixed on step3/sim), Endeavor. Weather 2.0% / terrain 1.3% are
mostly untracked durations (the root imports 0 = never expires).

These are the first numbers of their kind; Step 3's sim branch should be
re-measured against them (the tool is the regression check for the
turn model the way sim-fidelity is for the calc).

## 3. SPRT, bootstrap CI, 2 s think-time calibration

- `tools/audit/sprt.py`: Wald SPRT, H0 p0 = 0.5 vs H1 p1 = 0.55 (+35 Elo)
  at alpha = beta = 0.05 by default; bounds ±2.944 in LLR. Planning:
  ~520 decided games expected under either hypothesis at those settings
  (a 60-game leg essentially never crosses; the rule pays on paired-scale
  runs and on lopsided results — 60-20 crosses at n = 80). Hooked into
  `ab/run-ab.ps1 -Sprt` and `paired-watcher.ps1 -Sprt` (opposite
  verdicts on the two sides only).
- `paired.py` now prints a bootstrap 95% CI on the paired difference
  (games resampled per side, 2000 reps, vectorized); `bootstrap_diff_ci`
  is unit-checked to bracket the point estimate.
- **2 s vs 6 s calibration** (`tools/think_calibration.cpp`, 40 golden
  agent positions, 8 worlds, wall clock 1989 vs 5768 ms):

  | comparison | agreement |
  |---|---|
  | fast (2 s) vs slow (6 s), same seed | **38/40 = 95.0%** (search rows 33/35 = 94.3%) |
  | slow vs slow, different seed (noise floor) | 27/40 = 67.5% (search rows 22/35 = 62.9%) |

  Read: with the same sampled worlds, tripling the think time changes
  the decision on ~6% of search positions; re-drawing the worlds changes
  it on ~37%. The think-time effect is an order of magnitude below the
  world-sampling variance that every pool game already carries.
  **Verdict: a 2 s pool leg is justified as a regression gate** for
  changes that do not touch the search budget itself (sim / calc / state
  / opponent-model fixes): it triples throughput (~180 games/h) and the
  relative order of two builds is dominated by the same variance either
  way. Keep the 6 s budget for (a) any change to the search or its
  time/iteration accounting, (b) the final leg before a ladder run — the
  ladder plays at 6 s, and a 2 s leg says nothing about budget-dependent
  behaviour (deeper solver reach, world count saturation). This is a
  calibration on synthetic positions; the first real 2 s gauntlet leg
  should be run alongside a 6 s leg of the same pair once to confirm.

## 4. Paired ops end to end

`tools/ops/paired-run.ps1` (configs -> paired-launch -> paired-watcher ->
paired.py + conditionals.py -> `docs/paired-runs.md` row); `-WhatIf`
verified: writes both grind.json files exactly per CLAUDE.md "Grind
config" (guest names, empty passwords, absolute data_dir, seed 0) and
prints the four commands. Not exercised against the live ladder in this
session (a gauntlet was running from the main tree).

## 5. Learning lanes — plumbing only

`tools/ml/candidate_table.py` over the fix31 pool leg's decisions
(1,129 search decisions, K = 8): visit-argmax != played on 16.0% (the
search-mix rate), mean search-disagreement weight 0.41. The two
experiments and their pre-registered rules: `docs/learning-lanes.md`.
No training run.
