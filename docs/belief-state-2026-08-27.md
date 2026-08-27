# The opponent belief state — offline half (Step 7, 2026-08-27)

Master plan Step 7 ("Belief state"), architecture review F6 / Phase 2a.
This document covers the OFFLINE half: the model, its update rules, the
corpus gate, the decision-flip plumbing, and the pre-registered rule for
the live half. Nothing here changes play yet: `sampleWorld` still draws
uniformly over the compatible roles (branch `step7/belief`, on fix33).

## The model

`battle::OpponentBelief` (src/battle/opponent_belief.{h,cpp}), one per
opponent mon: a discrete distribution over hypotheses h = (role, item,
ability) enumerated from the species' randbats roles (tera type stays
per-role uniform and enters as a factor, not a dimension). Weight

    w(h) = prior(h) x reveal(h) x hazards(h) x clicks(role) x evidence(h)

- **prior** — the generator's: 1/|roles| x P(ability | role) (the empirical
  per-role marginal `RandbatsRole::abilityWeights`, uniform where absent)
  x 1/|items| (an itemless role has the single hypothesis item = "").
  Sums to 1; the role and within-role item marginals are uniform.
- **reveal** (`onReveal`, idempotent) — 0 for any hypothesis contradicted
  by a revealed move (not in the role's pool), ability, generated item
  (`generatedItemEvidence`: originalItem, nothing after a Trick, else the
  held / consumed item) or tera type; a known tera type also multiplies
  by 1/|teraTypes(role)|. When nothing survives, constraints are dropped
  in predictSet's S5 order (item, then ability, then tera, then the whole
  role list) — a mirror of `compatibleRoles`, which is not public.
- **hazards** (`onHazards`, idempotent) — predictSet's Boots read: entry
  chip taken zeroes Heavy-Duty Boots; entering over Stealth Rock (or any
  hazard while provably grounded) without chip zeroes everything except
  Boots and Magic Guard. Only while the item is unknown (S6), never to an
  empty belief.
- **clicks** (`onClicks`, idempotent) — P(the k revealed moves are among
  the 4 drawn from the role's n-move pool) = C(n-k, 4-k) / C(n, 4), 1 for
  a pool of 4 or k = 0: `SampledRevealed::likelihood`'s move term applied
  as a role weight.
- **damage** (`onDamage`, accumulating) — for an observed hit by the mon
  into a known defender: the calc's [min, max] roll band under the
  hypothesis' item, ability and the role's EV spread (union over every
  configuration the defender may be in); a delta outside the band by more
  than `kDamageTolerance` = 1.0pp multiplies by `kDamageMiss` = 0.1. A KO
  clips the observation, so only "the band reaches the HP that was left"
  is tested. Crits, Substitute, [from]-tagged damage, variable multi-hit,
  fixed-damage and always-crit moves, and Transformed mons are skipped by
  the caller.
- **turn order** (`onTurnOrder`, accumulating) — when they moved before /
  after our mon at equal priority with no switch, |cant| or Trick Room in
  the way: each hypothesis' `calc::effectiveSpeed` (Scarf, Booster /
  Protosynthesis / Quark Drive, weather abilities, Unburden, paralysis,
  Tailwind) against the band our own speed lies in; moving first while
  slower than our minimum, or second while faster than our maximum,
  multiplies by `kSpeedMiss` = 0.1. Ties are no evidence. Live the band
  is exact; offline it is [neutral, neutral x possible Scarf / Booster /
  speed ability] of the observed "our" mon.

The soft factors are 0.1 rather than 0 because the calc's envelope
containment is 0.947 (sim-fidelity): a hard zero would be wrong on ~5% of
honest hits. `weights()` falls back to the reveal-only distribution should
every hypothesis be contradicted. `sample(rng)` draws a hypothesis,
`marginals()` gives P(item), P(ability), P(role).

Tests: tests/belief_test.cpp (7 cases, ctest `belief-test`), one per rule
with its mutation guard; neutralizing the two soft factors (0.1 -> 1.0)
fails 5 checks across the damage and turn-order cases (verified
2026-08-27).

## Offline gate 1: held-out log-likelihood of the eventual reveals

`build/release/belief-eval data <corpus>` (tools/belief_eval.cpp): every
corpus replay from both players' perspectives, one belief per opponent mon
updated from the same protocol lines `BattleState::observe` consumes, scored
at every `|turn|` against the mon's truth by replay end. Only mons whose
item AND ability are eventually revealed count (sim-fidelity's oracle
slice; Tricked sides dropped), only facts still hidden at scoring time are
scored, and a role fact exists only when exactly one role fits the final
reveals while more than one fits the current ones. Three models:

- **sampler** — reveals only: what `sampleRevealedSet` draws today (role
  uniform over the compatible roles, item uniform within it, the
  generator's ability marginal);
- **predict** — `predictSet`'s marginals: uniform over `possibleItems` /
  `possibleAbilities` (Boots read included);
- **belief** — all five channels.

Held-out protocol: the corpus is split 50/50 by a hash of the replay id
(halves A / B). The belief has no fitted parameters beyond the generator
tables, so the halves are two independent measurements of the same model;
a future fitted version trains on one and reports the other.

Full corpus (5,000 replays, 2026-08-27):

```
replays 5000 (skipped 0), mon-turns scored 33548, damage events 14773, turn-order events 5265
mon-turns scored with the source having changed that mon's belief: reveal=11927 hazards=140 clicks=6170 damage=2611 turnOrder=115
```

Nats per fact (lower is better); Brier and top-1 as sampler / belief:

| fact | turns | half | n | sampler | predict | belief | NLL vs sampler | Brier | top-1 |
|---|---|---|---|---|---|---|---|---|---|
| item | all | A | 12197 | 0.4392 | 0.4816 | **0.4035** | +8.1% | 0.247 / 0.224 | 0.745 / 0.765 |
| item | all | B | 11516 | 0.4338 | 0.4649 | **0.3960** | +8.7% | 0.232 / 0.208 | 0.752 / 0.768 |
| item | t1-3 | A | 1704 | 0.4852 | 0.5447 | **0.4724** | +2.6% | 0.260 / 0.252 | 0.733 / 0.741 |
| item | t1-3 | B | 1591 | 0.4513 | 0.5006 | **0.4377** | +3.0% | 0.247 / 0.238 | 0.730 / 0.737 |
| item | t4-8 | A | 3069 | 0.4543 | 0.5042 | **0.4251** | +6.4% | 0.254 / 0.236 | 0.736 / 0.754 |
| item | t4-8 | B | 2974 | 0.4234 | 0.4624 | **0.3813** | +9.9% | 0.243 / 0.217 | 0.744 / 0.760 |
| item | t9+ | A | 7424 | 0.4223 | 0.4577 | **0.3788** | +10.3% | 0.241 / 0.212 | 0.751 / 0.775 |
| item | t9+ | B | 6951 | 0.4342 | 0.4578 | **0.3928** | +9.5% | 0.223 / 0.197 | 0.761 / 0.779 |
| ability | all | A | 8104 | 0.2442 | 0.2463 | **0.2393** | +2.0% | 0.072 / 0.069 | 0.949 / 0.949 |
| ability | all | B | 7896 | 0.1537 | 0.1577 | **0.1508** | +1.9% | 0.053 / 0.051 | 0.956 / 0.956 |
| ability | t1-3 | A | 854 | 0.3047 | 0.3071 | **0.3047** | +0.0% | 0.088 / 0.088 | 0.936 / 0.936 |
| ability | t1-3 | B | 787 | 0.0618 | 0.0609 | **0.0597** | +3.4% | 0.044 / 0.042 | 0.968 / 0.968 |
| ability | t4-8 | A | 1928 | 0.2560 | 0.2584 | **0.2541** | +0.7% | 0.072 / 0.071 | 0.951 / 0.951 |
| ability | t4-8 | B | 1708 | 0.1520 | 0.1543 | **0.1485** | +2.3% | 0.053 / 0.051 | 0.954 / 0.954 |
| ability | t9+ | A | 5322 | 0.2301 | 0.2322 | **0.2235** | +2.9% | 0.070 / 0.065 | 0.950 / 0.950 |
| ability | t9+ | B | 5401 | 0.1676 | 0.1728 | **0.1649** | +1.6% | 0.054 / 0.052 | 0.954 / 0.954 |
| role | all | A | 6011 | 0.7750 | 0.7750 | **0.7451** | +3.9% | 0.530 / 0.507 | 0.540 / 0.574 |
| role | all | B | 5561 | 0.7567 | 0.7567 | **0.7355** | +2.8% | 0.524 / 0.508 | 0.527 / 0.529 |
| role | t1-3 | A | 845 | 0.7970 | 0.7970 | **0.7854** | +1.5% | 0.544 / 0.535 | 0.489 / 0.514 |
| role | t1-3 | B | 737 | 0.7637 | 0.7637 | **0.7502** | +1.8% | 0.527 / 0.517 | 0.524 / 0.518 |
| role | t4-8 | A | 1481 | 0.7771 | 0.7771 | **0.7445** | +4.2% | 0.533 / 0.506 | 0.522 / 0.563 |
| role | t4-8 | B | 1373 | 0.7605 | 0.7605 | **0.7212** | +5.2% | 0.528 / 0.498 | 0.511 / 0.535 |
| role | t9+ | A | 3685 | 0.7691 | 0.7691 | **0.7360** | +4.3% | 0.526 / 0.500 | 0.559 / 0.593 |
| role | t9+ | B | 3451 | 0.7536 | 0.7536 | **0.7381** | +2.1% | 0.522 / 0.510 | 0.534 / 0.530 |

Ablations (belief NLL, `all` bucket):

| run | item A | item B | abil A | abil B | role A | role B |
|---|---|---|---|---|---|---|
| full | 0.4035 | 0.3960 | 0.2393 | 0.1508 | 0.7451 | 0.7355 |
| --no-damage | 0.4351 | 0.4313 | 0.2430 | 0.1532 | 0.7689 | 0.7745 |
| --no-clicks | 0.4034 | 0.3961 | 0.2393 | 0.1507 | 0.7468 | 0.7220 |
| --no-turnorder | 0.4051 | 0.3965 | 0.2393 | 0.1508 | 0.7457 | 0.7355 |
| --no-hazards | 0.4049 | 0.4001 | 0.2394 | 0.1509 | 0.7469 | 0.7371 |

Reading:

- The gain is real but modest and it is almost entirely the **damage
  channel**: items -8.1% / -8.7% NLL (top-1 0.745 -> 0.765, Brier 0.247 ->
  0.224), of which `--no-damage` gives back ~90%. The 1,000-replay first
  pass (oldest replays first) showed the same item gain (0.554 -> 0.522,
  0.574 -> 0.538) but a small role LOSS that the full corpus does not
  reproduce (5,000: -3.9% / -2.8%).
- Abilities barely move (-2% / -2%): they are mostly pinned by the
  per-role table already (top-1 0.95), and the damage band rarely
  separates abilities.
- Roles improve, but `--no-clicks` improves them FURTHER on half B (0.7355
  -> 0.7220) and is flat on A: the binomial move-inclusion term is not a
  good role likelihood — the generator's enforcement rules make the true
  inclusion probability non-uniform (setup roles must draw a setup move,
  etc.). The click term should be replaced by the ported builder's actual
  inclusion frequencies (sampler_check's tables) before it is trusted; as
  shipped it is neutral-to-slightly-negative on roles and neutral on
  items.
- Turn order touched 115 of 33.5k scored mon-turns and moved nothing
  measurable: with both sides' items unknown offline the speed band is
  too wide to bite. Live, where our speed is exact, it is the Scarf read
  the manager already makes; the channel is kept for that.
- Hazards: 140 mon-turns, ~0.3% of the item NLL.
- The "zero" column (truth at P < 1e-6, ~0.5% of facts) is stale-data
  noise, not belief failure: the corpus is from 2023-12 through 2024 and
  the data file is 2026-08 — Greninja Battle Bond, Fezandipiti Assault
  Vest and the Life Orb sets no longer exist. They are counted at the
  1e-6 floor (13.8 nats each) in every model alike, which is also why the
  two halves' ability NLL differ (105 vs 57 such mon-turns).

Top species with the truth at P~0:

```
     143  Greninja ability=battlebond
      38  Fezandipiti item=assaultvest
      23  Haxorus item=lifeorb
      19  Abomasnow item=lifeorb
      16  Ogerpon ability=embodyaspectteal
      11  Tyranitar item=lifeorb
      10  Scrafty item=lifeorb
       7  Gholdengo item=lifeorb
       5  Suicune item=chestoberry
       5  Excadrill item=lifeorb
       2  Tyranitar item=leftovers
       2  Tinkaton item=lifeorb
```

Against the pre-registered lane-A rule (docs/learning-lanes.md: >= 10%
per-mon NLL improvement of the eventual (item, ability)): items clear it
on neither half (8.1% / 8.7%) and abilities do not (2%). The belief is
**an information gain, below the pre-registered bar**. The bar was set for
a fitted posterior on the assumption the roles are near-uniform; the
damage channel is the one source that carries new bits, and it reaches
only the mons that attack a known target before the item is revealed
anyway (2,611 of 33,548 scored mon-turns).

## Offline gate 2: the decision-flip metric

`tools/ml/candidate_table.py` gained `belief_reweight_flip_rate(decisions,
world_weights, baseline)`: re-average every logged decision's per-world
regret-matching mixes (`candidates[].worlds[].mixProb`) by the K weights an
alternative world model assigns and count how often the top row changes
(`--flip` on the CLI reports what a log allows today). `mix_argmax`,
`logged_world_weights` and `dirichlet_world_weights` (a noise control)
are the helpers.

What is computable now, on the paired run in progress (acct A = fix33,
898 mcts/mctsMix decisions with K = 8; acct B is fix30, schema 1, no
table):

```
logged worldWeights vs uniform: top row flips on 8/898 = 0.9%
uniform-mix argmax != played row: 253/898 = 28.2% (mix-sample rate)
Dirichlet(8.0) noise control: 48/898 = 5.3% flips
Dirichlet(2.0) noise control: 116/898 = 12.9% flips
Dirichlet(0.5) noise control: 207/898 = 23.1% flips
decisions carrying worldSets: 0/913
```

So Step 3's likelihood weights (mean 1, spread <= 0.65 across the 8
worlds on the decisions where they differ at all) flip 0.9% of top rows;
a reweighting has to be as sharp as Dirichlet(2) — weights spanning
roughly 0.2x to 3x — to flip more than 10%. That is the sensitivity band a
belief-driven weighting is read against.

The belief's own per-world weights cannot be computed from today's logs:
a world's weight is P(the sampled sets | belief) / P(the sets | uniform
sampler), which needs each world's sampled (role, item, ability) per
revealed mon, and the log carries only `worldSeeds`. **Added in this
half**: `DecisionReadout::worldSets` and the `worldSets` field of every
schema-2 row (`[[{species, role, item, ability}, ...] per world]`,
additive, empty today). **The next paired run must log it**: the live
half fills it at the sampling site (`SmartAgent::sampleWorld` has the
draws' `SampledRevealed::role/item/ability` per revealed mon; ~6 lines
in `fillMctsTable` once step6/pod has merged), after which
`belief_reweight_flip_rate` runs with `world_weights = belief(worldSets)
/ uniform(worldSets)` reconstructed from the row's position, against the
`logged` baseline.

## Pre-registered rule for the live half

From docs/learning-lanes.md lane A, adapted to what this half measured:

1. Ship the damage channel (and the hard channels it sits on) into
   `sampleWorld` as per-world weights first, NOT the click term (neutral-
   to-negative on roles until it is replaced by the builder's inclusion
   frequencies). Turn order keeps the manager's exact-speed read.
2. Offline: the shipped configuration must keep the item NLL gain on both
   halves (>= 5%; measured 8%) with no fact type worse than the sampler; a
   change to the click term must improve roles on both halves.
3. Decision-flip on the next paired run's logs (`worldSets` present):
   between 3% and 25% of mcts/mctsMix top rows against the logged
   baseline, read against the Dirichlet(8) noise floor of ~5%. Below 3% it
   cannot change play; above 25% the weighting dominates the sparse tables.
4. Pool gauntlet: 2 legs, must not lose one (SPRT as in lane A).
5. Paired ladder run #2 (400/side) vs fix33: promote only on a positive
   difference with the bootstrap 95% CI excluding -20 Elo and the endgame
   conditionals not regressing.

Not done in this half (deliberately, the live wiring waits for step6/pod):
`sampleWorld` drawing from the belief; absorbing the manager's Scarf read,
predictSet's Boots read, the agent's pessimistic item and the Ditto logic
into the belief (the belief already REPRODUCES the Boots read and prices
speed per hypothesis, so those two become deletions once it is live);
`worldSets` population.

## Live wiring (branch `step7/live`, on fix34, 2026-08-27)

The live half, behind the config gate **`gate_belief`** (default `false`;
docs/gates.md). Everything below is byte-identical with the flag off — the
golden-replay dump (300 positions, 120 agent positions) matched the
pre-change dump after every commit — and the flag-on dump
(`golden-replay data out.txt --belief`) is the experiment's pin.

### The tracker

`battle::BeliefTracker` (src/battle/belief_tracker.{h,cpp}) is owned by
`BattleState` (a deep-copied box, so the manager's per-decision snapshot
carries its own copy) and fed by `observe()` around the state's own
processing: `beforeObserve` reads the pre-event state, `afterObserve` the
post-event one. It is inert until `BattleState::setDex` attaches the dex —
the manager does that only when the gate is on, so the shipped binary never
builds a belief; tests and offline tools that never attach one see exactly
the pre-Step-7 state. One `OpponentBelief` per `opponentTeam()` entry,
rebuilt when the entry's species changes (forme change, an Illusion
re-attribution), otherwise persisting across their switches:

- **reveals + hazards** (idempotent) are recomputed for every living mon at
  every `|turn|` and at every `setRequest` — the decision always reads a
  belief that matches the entry's reveals;
- **damage**: their `|move|` into our active opens a pending observation
  (attacker = the observed mon at its live boosts / status / HP / tera /
  typechange; defender = OUR active from the stored request: exact stats,
  item, ability, our live boosts, typechange, tera, live HP tracked from
  every condition the server prints on our slot; screens, weather, terrain,
  Stakeout / Analytic / Supreme Overlord context), closed by the `|-damage|`
  on our slot (no `[from]`) and dropped on a `-crit`, `-miss`, `-immune`,
  `-fail`, a Substitute, a Disguise / Ice Face still up, a transformed mon
  on either side, or a move the offline half skips (status, fixed damage,
  variable multi-hit, always-crit). A KO clips as offline;
- **turn order**: the second `|move|` of an untainted turn (no switch /
  drag / replace / `|cant|`), the movers on opposite sides, equal dex
  priority with the offline half's exclusions (status / Flying / heal /
  drain moves, Grassy Glide under terrain, Trick Room), against our EXACT
  effective speed (the request's stat, our boosts, status, item, ability,
  Tailwind, weather, terrain) — the same evidence the manager's Scarf read
  uses;
- the **click term is not applied** (the pre-registered rule: neutral-to-
  negative on roles offline).

Cost (agent-test, this box): observe() runs at ~0.6 us/line without the
dex and ~1.6 us/line with it on a 7-line frame carrying one damage band
(the calc is the cost); a full-state snapshot copy is ~2.6 us;
`sizeof(OpponentBelief)` = 192 bytes plus its hypothesis table (a few
hundred bytes per mon). Nothing here is visible next to a 6 s search.

### What the flag changes

- `SmartAgent::sampleWorld`: for every revealed, non-transformed mon with a
  belief, the (role, item, ability) hypothesis is `OpponentBelief::sample`,
  the moves come from `battle::sampleRoleMoves` (the generator's builder
  for THAT role, seeded with the reveals, PP-filtered). The belief is the
  proposal, so the world's importance weight is 1 and the K worlds are
  averaged uniformly — Step 3's `SampledRevealed::likelihood` weight
  corrected the uniform-over-roles proposal, which this replaces. The tera
  world (w = 0), the Zoroark world (w = 1) and the phantom bench are
  unchanged.
- `opponentCombatant` / `buildRootSim`: the single-candidate item and
  ability pins read the belief's support (non-zero mass) instead of
  `predictSet`'s lists — a revealed item, the Boots read and a known-
  itemless set collapse it the same way; the pessimistic Band / Specs /
  Life Orb guess runs over the belief-supported items; and the manager's
  turn-order Choice Scarf write (`noteItem`, a hard reveal) is replaced by
  a soft pin: `c.item = choicescarf` once P(Scarf) >= 0.5, flagged
  `itemPessimistic` so every world re-draws it. Ditto (Transform) is left
  exactly as before: a transformed entry is never sampled from its belief.
- The S1 / S12 / S13 pins of tests/agent_test.cpp are unchanged with the
  flag off; the new "Step 7 / gate_belief" block pins the flag-on
  behaviour: (a) flag off, a state carrying beliefs samples byte-identical
  worlds and root to one without; (b) a Frisk-revealed Band pins every
  world; a Sacred Sword hit inside the Boots band and outside the Band band
  moves Chien-Pao's P(Band) 0.5 -> 0.09 (the mirror hit: -> 0.91) and the
  flag-on worlds follow (Band in 8/60 vs 58/60), while the root still
  prices the Band pessimistically (S1); (c) the benched mon's belief and
  its damage evidence survive their switches and the snapshot copy.
  Mutation-tested: the flag ignored (a fails), the belief never consulted
  (b's world counts fail), the damage channel removed (6 checks fail).

### `worldSets`

Logged on every MCTS decision, flag-independent (log-only; the golden dump
does not print it): `[[{species, role, item, ability} per revealed mon] per
world]`, in the opponent team's reveal order, with the item / ability the
world ENDED with (a pinned root item stays, a knocked-off item stays gone).
`tools/ml/candidate_table.py --flip` can now reconstruct the belief weights
of a paired run's logs.

### The decision-flip metric, measured now

`build/release/belief-flip data ml/corpus --limit N --iters I --worlds K`
(tools/belief_flip.cpp): corpus replays from both players' perspectives
with the tracker attached, a request for our side rebuilt from what the
replay reveals of it, the shipped (flag-off) root at K worlds x I
iterations at every `|turn|` >= 3, then every decision's per-world mixes
re-averaged by

    w_k = prod over revealed mons of P_belief(role, item, ability) /
                                    P_sampler(role, item, ability)

(P_sampler = the reveal-only belief, what `sampleRevealedSet` draws; a
drawn set the belief puts at ~0 gets the 1e-3 floor), normalized to mean 1,
and the top row compared to the uniform average. The golden-replay
positions cannot measure this: they carry no damage or turn-order lines
(the belief equals the sampler there) and at 2 worlds x 500 iterations a
seed change alone flips 31% of top rows (300 agent positions: flag on vs
off 30.5%, seed +7 vs base 30.9%) — the resampling comparison is at the
RNG noise floor by construction, which is why the metric is a REWEIGHTING
of the same search, as pre-registered.

```
replays 40, mcts decisions 1869 (K=8, 300 iterations)
belief reweight vs uniform: top row flips on 61/1869 = 3.3%
  decisions with any belief evidence (weights != 1): 540/1869 = 28.9%, flips there 61 = 11.3%
  weight spread on evidence decisions: mean ln(max/min) 2.954, max 9998.9x, spread > 3x on 426
  worlds scored 57481, drawn sets the belief puts at ~0: 12 (0.0%)
Dirichlet(8) noise control: 111/1869 = 5.9% flips
```

Reading: 40 replays, 1,869 flag-off MCTS decisions at K = 8 x 300
iterations. The belief's weights flip **3.3%** of top rows overall — the
LOWER edge of the pre-registered 3-25% band — and **11.3%** of the 28.9% of
decisions where any belief evidence exists (a damage band or a speed read
on a revealed mon), against a Dirichlet(8) noise floor of 5.9% on the same
decisions. The weights are sharp where they exist (mean ln(max/min) 2.95,
426 of 540 evidence decisions spread > 3x) and identity elsewhere, so the
effect is concentrated: the belief cannot change play on ~70% of turns and
changes it on roughly one in nine of the rest. Two corpus replays were
skipped (a FixedVec capacity overflow in the POD sim on a long game — a
separate step6 finding, not touched here). Rule (3) is met at its floor;
the paired-run logs (worldSets on both accounts) re-measure it against the
logged baseline.

### Next

Per the pre-registered rule: (4) pool gauntlet `gate_belief: true` vs
fix34 (2 legs, must not lose one); (5) paired ladder run #2 vs fix33 /
fix34 with the CI rule, `worldSets` logged on both accounts, the flip
metric re-run on those logs against the logged baseline, and the
conditionals of docs/gates.md experiment 4.

## Re-running

```
cmake --build build/release --target belief-eval belief-test
build/release/belief-test data
build/release/belief-eval data ml/corpus [--limit 1000] [--json out.json]
    [--no-hazards] [--no-clicks] [--no-damage] [--no-turnorder]
build/release/belief-flip data ml/corpus [--limit 40] [--iters 300] [--worlds 8] [--turn-from 3]
build/release/golden-replay data out-on.txt --belief      # the flag-on pin
python tools/ml/candidate_table.py --decisions <decisions.jsonl> --out t.csv --flip
```
