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

## Re-running

```
cmake --build build/release --target belief-eval belief-test
build/release/belief-test data
build/release/belief-eval data ml/corpus [--limit 1000] [--json out.json]
    [--no-hazards] [--no-clicks] [--no-damage] [--no-turnorder]
python tools/ml/candidate_table.py --decisions <decisions.jsonl> --out t.csv --flip
```
