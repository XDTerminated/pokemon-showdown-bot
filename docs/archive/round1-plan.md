# Round 1 build plan: MCTS-DUCT + sampled opponent worlds

> **ARCHIVED 2026-08-27 (master plan Step 5). Historical: dated August
> 2026; round 1 shipped and every number below has since changed** (K=8
> worlds, 6000 ms, the 0.75 visit band replaced by the RM+ mix in fix28).
> The live description is `docs/pipeline.md`; the lineage `docs/history.md`.
> Paths below are the pre-split layout: the MCTS engine is now
> `src/bot/search/mcts.{h,cpp}`, the world sampler
> `src/bot/agent/smart_agent_worlds.cpp`, the simulator
> `src/bot/search/search_sim.cpp`. Kept only as provenance for the design.

Replaces pure maximin as the decision engine (research: foul-play's architecture, 88% GXE).

## 1. src/bot/search/mcts.{h,cpp} — decoupled-UCT MCTS over the existing simulator
- Reuses `search::SimState`, `simulateTurn`, `evaluate`, `legalActions`, `dropUselessMoves`.
- Node: per-side action stats (visits, total score) — each side independently
  maximizes UCB1 `avg + sqrt(2 ln N / n_i)`; simultaneous actions resolved by
  `simulateTurn`; child keyed by (ourAction, theirAction) pair.
- Rollout value: `sigmoid(0.0125 * (evaluate(leaf) - rootEval))` (poke-engine:
  ~200 points ≈ 1.0). Backprop score to our side, 1-score to theirs.
- Depth limit ~12 turns then evaluate; terminal = side wiped (use graded value
  0/1 with slight faster-win bonus).
- Time budget per call (ms), check clock every 256 iterations.

## 2. Sampled opponent worlds (in SmartAgent)
- Instead of one pessimistic world: K worlds (default 4); each samples for every
  opponent mon a CONCRETE item/ability/4-move set uniformly from its
  PredictedSet possibilities (moves: sample 4 from possibleMoves; keep revealed
  moves always included). Known values stay fixed.
- Run MCTS on each world with budget/K; AGGREGATE ROOT POLICIES (visit counts
  per our-action), never values. Pick: keep actions >= 0.75 * best weight,
  weighted-random (existing band logic).

## 3. Config/wiring
- config: `agent` gains "mcts" (make it the default), `search_time_ms` (default
  2500), `sample_worlds` (default 4). `search_depth` still used by "smart".
- BattleManager: instantiate MctsAgent alongside; dispatch by agent name.
  MctsAgent shares SmartAgent's request/state -> SimState builder (refactor the
  builder into a shared helper or reuse SmartAgent code path with a flag).
- Keep overrides (guaranteed KO, priority finisher) and tera gates identical.

## 4. Tests (tests/mcts_test.cpp)
- Scenario A: guaranteed 4x KO available -> MCTS picks it (>=8/10 runs).
- Scenario B: passive Blissey vs Garchomp with Corviknight bench -> switches.
- Glare regression: never clicks no-op status (useless filter shared).
- Budget test: 2500ms budget respects wall clock within 2x.

## 5. Deploy
- grind config: agent "mcts", search_time_ms 2500, sample_worlds 4, release
  build. Compare next session's contested win rate vs the 33% baseline.
