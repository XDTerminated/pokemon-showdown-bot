# Architecture review — 2026-08-26

Read-only survey of the whole tree (CLAUDE.md, docs/, memory, all of src/,
tools/, tests/) with four parallel readers (search+eval, agent,
state/calc/model/manager, tooling/ML/validation) and spot verification.
Question asked: is the *structure* the thing limiting strength, and what
structural changes would raise strength or velocity? Findings first, then a
ranked plan. Nothing here was changed in code.

> Cross-reference (Step 5, 2026-08-27): the compute-saturation verdict
> (auto-memory `compute-saturation-verdict`, docs/history.md "Closed by
> measurement") measured more *time* and more *worlds* on the string-keyed
> state; F1 / Phase 1 below is the node-rate experiment it never ran. Steps
> 2 and 8 of `master-plan-2026-08-26.md` have since delivered Phase 0 and
> Phase 4; progress per phase is tracked in `docs/history.md`.

## The one-paragraph verdict

The bot is a well-audited **determinized-sampling MCTS over a string-keyed,
copy-per-ply simulator**, wrapped in ~900 lines of unmeasured heuristic
pre-emption, fed by three half-models of the game state that are re-glued on
every decision, and validated by a harness whose resolution (±20 Elo per
week) is coarser than most of the effects being tested. Every validated
strength step in the lineage (fix15 prior, fix23/25 solvers, fix28 RM+ mix)
came from the search/model side; none came from the heuristic layer. The
"compute is saturated" verdict was measured on a representation whose per-ply
cost is dominated by heap allocation, and it measured more *time*, never more
*nodes per unit time*. The structural levers, in order: (1) log what the
search knows, (2) make the state a POD and the worlds parallel, (3) one
belief state with damage-observation inference and weighted worlds, (4)
one shared information-set tree instead of 8 serial determinized trees,
(5) a fast in-tree game driver so measurement stops costing a week.

## Findings

### F1. The search state is expensive by construction

**Status (Step 6, 2026-08-27): DONE on branch step6/pod — POD state
(interned symbols, enums, inline lists, trivially copyable SimState,
int-keyed damage memo), seven golden-identical commits; measured ~3.5x
iterations per decision vs fix33 (6v6 agent position, golden-replay --bench 1: ~250k -> ~880k iterations per 6 s; the tiny mcts-test 1v1 position ~160k -> ~360k it/s = 2.2x — the memo-hit path and per-node tree bookkeeping, not the state copy, dominate there).**

`SimState` (search.h:238) holds 12 `SimMon`s, each with ~9 `std::string`s and
5 `std::vector<std::string>`s (species, ability, item, status, types, tera,
moves, usedOnceMoves, baseTypes, roostTypes, choiceLock, lastMove). It is
copied whole on every simulated turn (`applyTurnPrelude` search_sim.cpp:1369,
unconditionally from `runTurn` :1195), again per MCTS visit (mcts.cpp:155),
recursively to depth 12, and again per solver branch (endgame.cpp:557).
Identity is string compares everywhere (`ability == "magicguard"`), every
dex lookup re-runs `util::toId` (allocates), `Dex::species()` does a
substring prefix walk on misses (dex.cpp:311), the type chart is a
map-of-maps (dex.h:152), and the damage memo hashes six strings per
combatant per call and keys on `hpPercent` so every 1% chip is a miss
(calc.cpp:143).

Measured: ~100k iterations/s per world in the small mcts-test position
(98% memo hit rate). In a 6v6 position with ~9x9 joint actions per node and
a 750 ms world budget, the root payoff matrix is sparse enough that the
0.10 mix floor exists to cover unvisited pairs (mcts.cpp:278-296). The
compute-saturation experiments (12 s, 16/24 worlds) tested *longer* at
this node rate; nobody has tested *cheaper nodes*. A POD state with
interned ids is plausibly 5-20x on node rate.

### F2. Nothing inside a decision is parallel

K=8 worlds run serially (smart_agent.cpp:1464-1485), each `runSearch`
single-threaded. The rng is `thread_local`, the damage memo is
`thread_local`, `dex_` is const: the worlds are already independent. A
thread pool over worlds is a 4-8x wall-clock reduction at zero behaviour
change — usable either as the same search in ~1.5 s (3-4x more ladder
games per session, the binding constraint on measurement) or as more
nodes in 6 s.

### F3. There is no canonical game state; there are five

- `BattleState` — their side + field, an event ledger (boosts per *side*,
  not per mon; accuracy/evasion stages dropped; durations stored as bools
  even though `|turn|`/`|-sidestart|` would let it count them).
- `Request` — our side, a transient parse; PP is used only as `pp <= 0`
  and never reaches the sim (`SimMon` has no PP field; bench moves have
  none at all, smart_agent.cpp:909).
- `SimState` — rebuilt by hand in `choose()` (smart_agent.cpp:875-1290),
  with root-only agent flags smuggled in (`rootSwitchVeto`, `*Threat`,
  `rootHidden`, `leafNet`, `themProfile`) that `evaluate()` reads, so a
  hand-built test state runs a different evaluator than production.
- `SmartAgent` members — cross-turn memory (`moveFailCounts_`,
  `sacksAgainst_`, `recentTurns_`, `usedOnceThisStay_`) invisible to
  snapshots, logs, and reconnect resets.
- `BattleManager` — turn-order scratch for the Scarf read, which
  *mutates* `BattleState` from outside (battle_manager.cpp:483) so the
  inference is later indistinguishable from a real `|-item|` reveal.

Concrete information lost at the join: our PP; every duration (screens,
Tailwind, weather, terrain, Trick Room hard-coded 3 at :880); their
sleep/tox/Taunt/Encore counters (fields exist in `SimMon`, root fills 0);
our exact HP (floored to whole percent before the 1v1 solver's
"honest" straddle branches). The 12-ply search cannot see Tailwind or a
screen expiring, or Rest waking, because nobody stores when they started.

### F4. Three mechanics implementations, four inference owners

Damage lives in `calc.cpp` (dispatching on *display names*: `"Knock Off"`),
turn resolution in `search_sim.cpp` (dispatching on *ids*: `"knockoff"`),
and the protocol's *report* of the same mechanics re-implemented as
bookkeeping in `BattleState::observe` (White Herb, Transform, Shed Tail,
Eject Button, Illusion). The audit found rules right in one place and wrong
in another because that is the only way this shape can fail. The agent
adds a fourth: `ourDamage`/`opponentThreat`/`sweepPenalty`
(smart_agent_threat.cpp) with their own item lists and an explicit
"mirror of the evaluator's census" with copied constants (30, 0.45, 0.15,
/60). Any calc or eval change must be hand-ported into these.

Set inference is split across `BattleState` (Boots, PP), `battle_manager`
(Scarf), `opponent_model` (roles, Choice lock) and `SmartAgent`
(pessimistic item, Ditto, fail memory).

### F5. The heuristic layer is large, load-bearing, and unmeasured

`choose()` is ~1500 lines: ~120 of search invocation, ~130 of root import,
~900 of pre-emption and post-hoc rewriting (gKO shortcut with 12 vetoes,
priority finisher, finish rules, root switch vetoes, scored sacks,
anti-churn, tera rewrite, withdraw-block). ~70 hand constants, each from a
single-game post-mortem, none pinned by value in tests. **No stage has ever
been A/B'd on or off.** Three bins:

- Cross-turn memory the root can't have (fail counts, sack cap, observed
  wall): legitimate, but the facts belong in `battle_state`.
- Re-derivations of what the sim already models (gKO vetoes, recoil,
  finish rules, doomed-switch veto): deletion candidates once the world
  sampler carries the worst-case item (the one thing the shortcut does
  that a single-item-per-world search cannot).
- Post-hoc rewrites of the search's answer (tera stripped/added after
  search, withdraw-block, anti-churn gate 0.04 never re-measured after
  fix28 changed root statistics): the played action is not the evaluated
  one. Most suspicious.

The search also never sees the raw move list: `sim.us.mons[active].moves`
is the pre-filtered `evals` (:892), and the emission path cannot fall back
to a filtered row.

### F6. Opponent model: uniform over roles, evidence dropped, worlds unweighted

`predictSet` is a hard filter → uniform union; `sampleRevealedSet` picks a
compatible role uniformly. Click history never reweights (a Bulky mon that
clicked Roost 3x samples the same as one that clicked Knock Off 3x). The
richest evidence channel — **observed damage vs the calc's exact roll
bands** (Band/Specs/LO/Eviolite/AV separable from one hit) — is not used at
all. Turn order is observed every turn and thrown away unless the narrow
Scarf pattern matches. Team-level generator constraints apply only to the
hidden draw. The 8 worlds are averaged at 1/8 each regardless of
likelihood; opponent tera exists only in world 0, Zoroark only in world 1.
The live `OpponentProfile` reaches the search *only* through PUCT's
prior — not sampling, not solvers, not eval.

### F7. MCTS is determinized, serial, and equilibrium-aware only at the root

Each world is its own tree; below the root, both sides are independent
bandits (mcts.cpp:180) — the best-response spiral RM+ fixed at the root is
present at every interior node. Nodes key children by per-node action
*index* (:111), so trees cannot be shared across worlds (no canonical
action id). Each world also assumes its sampled hidden info is known to
the opponent (determinization, not information-set search). The opponent's
KO replacement and pivot target are greedy heuristics inside the "physics"
(`bestReplacement` search_sim.cpp:191, `replaceFainted` :1037), so the tree
can never discover them bringing in a counter — which is precisely the
mined long-game mechanism ("setup while we lead", "cleanup
misevaluation"). Three simulator modes (EV/sampled/forced) share one
`runTurn` via ternary chains; EV mode is a `>= 0.5` majority-vote
discretization, not an expectation, and `hpUncertainty` is the patch that
detects that after the fact. `hashSide` (endgame.cpp:54) must mirror every
`SimMon` field by hand — a latent memo-collision bug per new field. The
solver pre-pass is additive to the MCTS budget (up to 7.5 s/decision).

### F8. The decision log discards the candidate table

`decisions.jsonl` rows carry state + chosen action + `v`, `d`, `pwin`
only (decision_log.cpp:84-97). Per-action visits, `mixProb`, `avgScore`,
per-world values and world seeds are gone at the point of decision. Every
non-dead learning idea in memory (search-disagreement-weighted prior,
decision-flip offline metric, "would model X have changed the pick") needs
exactly that table. This is why every model idea has cost a week of
ladder time instead of an afternoon of offline replay. `win_prob.h`
coefficients are hand-pasted with no provenance to `calibration.json` and
were fitted on a pre-fix28 `v` distribution.

### F9. Measurement is the binding constraint

Pool: ~55-70 games/h, 60 games/leg resolves ±12.6% WR; the "lose a leg"
rule triggers at 27-33, which a champion loses to itself ~35% of the time.
Blind to the exploitability axis (fix28 read even in pool, +57 on ladder).
Paired: sd ≈ 25 Elo at 400/side, 2-4 days, fragmented every time; +30 Elo
at p<0.05 needs ~2×700 games. No sequential stopping rule, no bootstrap.
There is no in-tree full-game driver: the sampled-mode simulator runs
thousands of turns/s but nothing plays a game from team generation to
`|win|`, no `seed` config exists, and MCTS/agent seed from `random_device`.
`mcts_test` has 12 checks for the component that decides most turns.
Mutation testing is a manual practice, not a tool.

### Minor

- Opening branch (smart_agent.cpp:240) picks BP×acc×STAB unsearched — only
  when the request precedes the lead reveal; rare.
- `predictSet` is recomputed inside every threat helper per decision
  (7 call sites in smart_agent_threat.cpp); trivially cacheable.
- The solvers sample 4 worlds and MCTS then samples 8 fresh ones.
- `lastRootSim_ = sim` copies the whole state per decision for logging.
- Three near-identical stat structs; `contextPWin` == `contextPWinLogistic`.

## Ranked plan

Ordered by (expected strength or velocity gain) / (risk × invasiveness),
with dependencies. Phases 0-1 are pure engineering with golden pins; the
strength theses start at Phase 2 and are validated with the existing
pool + paired protocol.

### Phase 0 — cheap, zero-risk, do first (days)

0a. **Log the root candidate table** (per-action visits, mixProb,
    avgScore, per-world value, world seeds, and the *stage id* that
    decided). Unlocks every offline metric. ~50 lines.
0b. **Parallelize the K worlds** on a thread pool (F2). Keep 6 s at first
    and measure iterations/decision; then decide whether to bank it as
    time (more games/session) or nodes.
0c. **Gate flags** for every heuristic stage in config (defaults = current
    behaviour) so stages can be A/B'd off; pre-register gKO-off first
    (11% historical wrong-fire rate), then finish rules, then anti-churn.
0d. **Count durations and keep PP in `BattleState`**: `startedTurn` on
    screens/Tailwind/weather/terrain/TR/sleep/tox/Taunt/Encore for both
    sides, store the latest `Request`, fill `SimSide::*Turns`,
    `SimMon::sleepTurns/toxCounter` and our PP at the root instead of 0.
0e. Cache `predictSet` per decision; let MCTS reuse the solver's worlds;
    move root-only threat flags out of `SimMon` into an explicit
    `RootContext` passed to `evaluate` (tests then run the production
    evaluator); centralize the scale-coupled constants (sigmoid 0.0125,
    ×400 inverse, census 80, band, tera 25/15, hidden 140) in one struct.

### Phase 1 — the POD state (1-2 weeks, mechanical, golden-pinned)

1. Dense integer ids for species/moves/items/abilities/types at `Dex`
   load; 18×18 type-chart array; enums for status/weather/terrain;
   `Combatant`/`SimMon`/`SimState` fixed-size and trivially copyable
   (`moves[4]`, `types[2]`); strings only at the protocol boundary
   (`observe`, `Request::parse`, `/choose`). Derive `hashSide` from one
   field list. Pin with calc vectors, sim-fidelity, all 9 suites, and a
   decision-log replay of logged positions (0a) asserting identical root
   tables under a fixed seed. Expected 5-20x node rate; this is the
   experiment the saturation verdict never ran, and it makes Phases 2-3
   cheap. Do not add fields to the string-keyed state in the meantime.

### Phase 2 — one belief state (strength thesis: information)

2a. `OpponentBelief` per mon: weights over (role, item, ability) updated by
    reveals (hard), click history (soft), **damage observations** (run
    the calc over candidates per `|-damage|`, zero out candidates whose
    band excludes the observed delta), and turn-order speed bounds.
    Absorbs the Scarf read from the manager, Boots from `predictSet`, the
    pessimistic item and Ditto logic from the agent. Offline gate exists
    *now*: held-out log-likelihood of eventual reveals on the 5000-replay
    corpus vs the uniform sampler, then decision-flip rate on logged
    tables (0a) — an information metric, not an agreement-with-search
    metric, which is why this lane is not subject to the closed-lane
    verdicts.
2b. **Weighted worlds**: average the per-world RM+ mixes by world
    likelihood (can ship before 2a with role-prior × click-evidence
    weights). Small change at smart_agent.cpp:1486.
2c. Route the gKO facts *into* the search (a pessimistic-item world, or a
    root prior) instead of around it, then delete the vetoes the
    measurement in 0c allows.
2d. One damage/threat oracle: delete the agent's mirrors and compute
    threat/revenge/census from `search::` helpers over the root state.

### Phase 3 — the search (strength thesis: depth + game theory)

3a. **Opponent replacement and pivot target as tree decisions**: `runTurn`
    returns a pending-replacement flag; MCTS and both solvers expand a
    forced-choice node. Directly targets the mined long-game mechanisms.
3b. **Shared information-set tree**: one tree keyed by canonical action
    ids (move id / switch species), each iteration draws a world,
    expansions use the union of legal actions, RM+ on the pooled joint
    table (8x more root visits; the 0.10 floor becomes unnecessary).
    Optionally RM+ (or decoupled regret matching) at interior nodes.
3c. Split the three sim modes behind a `Dice` policy object; drop EV's
    `>= 0.5` gates (branch cheap binaries, or run N sampled turns for the
    threat helpers). Removes the fix10/fix12 bug class structurally.
3d. Decompose `choose()` into stage objects over one context struct
    (prerequisite for clean 0c flags and per-stage unit tests).

### Phase 4 — measurement (velocity thesis)

4a. `tools/selfplay.cpp`: team generation from the randbats data,
    `playGame(agentA, agentB, seed)` over `simulateTurn` with sampled
    worlds in the loop (not oracle knowledge), a `seed` config key,
    explicit RNG threading. 1000 games in minutes as a *regression* gate
    for search/eval changes (exploitability changes still need ladder).
4b. Replay real logs through `simulateTurnForced` and diff state — the
    first fidelity measurement of the *turn model* (sim-fidelity only
    bounds the calc).
4c. SPRT stopping rule for pool and paired; bootstrap CI in
    `paired_difference`; 2 s think-time for pool gates once one
    calibration run shows relative order is preserved.
4d. Automate paired ops end to end (config gen, replay fetch, audit,
    ledger row). Mutation harness over named guards.

### On the RL question

Self-play RL is blocked by exactly three missing pieces — a fast
full-game env (4a), candidate-level logging (0a), and a turn-model
fidelity measurement (4b) — not by ideas. Until those exist any
"structurally different" learner trains on an unmeasured simulator and is
judged by a harness that resolves ±20 Elo per week. Phases 0, 1 and 4 are
therefore also the prerequisites for that road, whichever way the
incremental loop goes.

## What NOT to do

- More think-time or worlds on the current representation (closed).
- Leaf-net or static-eval work before 0e (the hook has two call sites to
  keep in lockstep and tests run a different evaluator).
- Policy-prior retraining on more data (measured −46 Elo); a third attempt
  needs 0a and a changed objective.
- Adding heuristics to `choose()` from single-game post-mortems without a
  gate flag and a pre-registered pool leg.
- A move-effect table as a project: the missing mechanics (trapping,
  Future Sight delay, Perish Song, multi-hit interactions) are missing
  *state*, not missing dispatch. Do it opportunistically after 3c.
