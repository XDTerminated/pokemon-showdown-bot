# Learning lanes (Step 8, plumbing only)

Two gated experiments the master plan (docs/master-plan-2026-08-26.md,
Step 8) allows once the candidate-table log exists. This file holds the
plumbing that now exists, the pre-registered decision rules, and what is
deliberately NOT done (no training run has been made under Step 8).

Context that must not be forgotten (CLAUDE.md "Closed by measurement",
docs/history.md, memory `policy-net-offline-accuracy-trap`,
`leaf-distillation-null`):

- The eval-side lane is closed four times over; a leaf net that tracked
  search values at R² 0.935 offline was null in play.
- The prior-side lane has one negative result: policy net v4 (+2pp held-out
  top-1 from 2.5x data) measured **-46 Elo** paired (v5, p=0.073).
  Offline accuracy on human-predictable decisions is not usefulness to MCTS.
- Both lanes therefore need a metric that speaks to the search, not to
  offline accuracy: the **decision-flip rate** on real root tables.

## Plumbing (exists)

- `tools/ml/candidate_table.py` — schema-2 `decisions.jsonl` → one flat row
  per (decision, candidate) with `visits`, `mixProb`, `avgScore`,
  `visitShare`, the per-world columns, `chosen`, and the position context;
  CSV or `.npz` (numpy only). Library helpers:
  - `iter_candidate_rows(path, stages)`, `group_by_decision(rows)`
  - `flip_rate(decisions, alt_scores)` → (rate, flipped, counted): fraction
    of decisions whose alternative argmax ≠ the played row.
  - `search_disagreement(rows)` → 1 − mix share of the visit-best row: a
    per-decision weight in [0, 1] that is high where the search itself
    would not follow a visit-proportional (prior-like) choice.
  Measured on the fix31 pool leg (ab/logs/run-20260826-212338, side A,
  1129 search decisions, K = 8 worlds): visit-argmax ≠ played on 16.0%
  (the search-mix rate, in the expected 5-15% window's upper edge), mean
  disagreement weight 0.41.
- `tools/policy_featurize` + `tools/ml/train_policy.py` /
  `export_policy_net.py` (Step 3 of the 2026-08-18 round) — the existing
  im2 pipeline; `train_policy.py` accepts per-row weights only after the
  change described under lane B.
- `ml/corpus/` (5000 replays ≥ 1500) + `ml/manifest.jsonl`; `ml/scrape.py`.
- `tools/turn-fidelity` (Step 8) — the turn-model measurement any learned
  component would train against.

## Lane A — opponent-set posterior from the corpus

Goal: replace the uniform-over-compatible-roles draw in `sampleRevealedSet`
/ `sampleHiddenTeam` with the empirical posterior P(role, item, ability,
moves | species, reveals so far) estimated from the corpus (both sides of
5000 games = 60k generated sets with their eventual reveals).

Plumbing needed (not written): a corpus pass that, per species, counts
(role-compatible set, revealed evidence) pairs — `predictSet` already
computes the compatible-role filter, `sim_fidelity.cpp`'s oracle pass
already recovers the eventually-revealed item/ability per mon.

Pre-registered decision rule:

1. Offline: the posterior's held-out log-likelihood of the eventually
   revealed (item, ability) must beat the uniform draw by ≥ 10% (per-mon
   mean NLL) on a 20% game-level holdout. Below that, the lane closes
   without a play test — the generator's roles are near-uniform by
   construction and there may be nothing to learn.
2. Decision-flip: re-running `golden-replay --agent 120` with the posterior
   sampler must flip ≥ 5% of the search-stage (`mcts`/`mctsMix`) decisions
   relative to the uniform sampler under the same seed. A sampler that
   changes the worlds but not the decisions cannot change play.
3. Pool gauntlet (2 legs, SPRT-stopped at p0 0.5 / p1 0.55, α = β = 0.05,
   cap 120 games per leg): must not lose a leg.
4. Paired ladder run (tools/ops/paired-run.ps1, 400/side): promote only on
   a positive difference with the bootstrap 95% CI excluding −20 Elo, plus
   the endgame conditionals not regressing.

## Lane B — policy-prior attempt #3 (search-disagreement weighting)

Goal: retrain the 47-feature prior with the objective changed, not the
data volume: weight each training decision by how much the search
disagrees with a prior-like choice at that position (the
`search_disagreement` weight above, taken from the bot's own logged root
tables, joined to the imitation rows by position features), so the net
spends capacity where a prior actually steers MCTS. Rating-conditioning is
the second lever, tried only if the first fails offline.

Plumbing needed (not written): a per-row `weight` column in the
`policy-featurize` output (join key: battle id + turn for bot games; for
corpus games the disagreement weight must come from running the search on
the reconstructed position, which the candidate table makes possible but
no tool does yet); `train_policy.py` reading the weight into the listwise
loss.

Pre-registered decision rule:

1. Offline gate is NOT accuracy. The gate is the decision-flip rate of the
   new prior against the shipped one on the golden agent positions
   (`golden-replay --agent 120`, fixed seed, fixed iterations): the new
   prior must flip between 3% and 25% of `mcts`/`mctsMix` decisions. Below
   3% it is the same prior; above 25% it is noise-dominated (the sparse
   joint table becomes the prior's echo).
2. Self-play regression gate: `selfplay --games 1000 --iterations 300
   --worlds 2` new-prior vs shipped must be ≥ 48% (the driver cannot see
   exploitability, so this is a no-harm gate, not a promotion criterion).
3. Pool gauntlet as in lane A.
4. Paired ladder run as in lane A. The v5 result (−46 Elo) is the number to
   beat; anything inside its CI is a second confirmation that the prior
   lane is closed.

## What is explicitly not done here

- No corpus statistics were computed, no net was trained, no header
  regenerated (`src/bot/eval/policy_net.h` is byte-original).
- Neither lane starts before Step 3's weighted worlds land: lane A's
  posterior is a per-world weight, and lane B's disagreement weight is
  only meaningful on the world mix Step 3 produces.
