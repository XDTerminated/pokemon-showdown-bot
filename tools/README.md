# tools/

Offline tooling. Everything here used to live as copy-pasted per-session
scripts in the Claude session scratchpad; consolidated 2026-08 with
parameterized paths (every script takes its inputs as arguments; the
ops scripts keep the last paired run's values as documented defaults).

## C++: tools/cpp/ (built by CMake)

- `replay_extract.cpp` — replay JSONs -> imitation-learning rows (schema 2:
  full-roster bench, forced-switch flags).
- `policy_featurize.cpp` — schema-2 rows -> per-candidate 47-feature training
  rows for the im2 policy net, using the SAME feature builder live inference
  uses (`src/bot/eval/policy_features.cpp`), so train and serve featurization
  cannot drift. Two-pass: pass 1 builds the population prior tables from the
  train split (deterministic replay-id hash, default 80/20, whole games on
  one side; sp_act thresholded at count >= 5), pass 2 emits features with a
  leave-one-out debias on train rows (each row's own contribution subtracted
  from every count it incremented). Drops forced rows, off-pool chosen moves
  (Struggle/transform/Illusion artifacts, ~0.4%) and out-of-bench switch
  targets; counts on stderr.
- `sim_fidelity.cpp` — replays real games through the damage calc and scores
  predicted min..max damage vs what the server actually dealt. Excludes crits,
  KO-clipped observations and Trick-transferred items — each of those, when
  unexcluded, made the bot look broken when it wasn't (see git history).
- `golden_replay.cpp` — the behaviour-preservation gate for refactors:
  `golden-replay <data_dir> <out.txt> [--positions N] [--agent M] [--iters I]`
  builds seeded synthetic positions from the randbats data and dumps the
  evaluator, the maximin, both endgame solvers, the MCTS root table (fixed
  iterations, fixed seed) and the full `SmartAgent::choose()` pipeline
  (stage, reason, v/d/pwin, candidate table) to a text file; two builds are
  behaviour-identical iff the dumps are byte-identical (`fc` / `diff`). The
  logged decisions.jsonl archive carries state summaries, not requests, so a
  replay of real positions is not reconstructible from it — this is the
  substitute. `--bench T [--benchpos K]` times one production-budget
  decision (6 s, 8 worlds) on T threads and prints its iteration count.
  The seeded position builders live in `golden_positions.h` (shared with
  think-calibration; the RNG draw order is part of the golden contract).
- `selfplay.cpp` (Step 8) — full-game driver over the sampled-mode turn
  model: `selfplay --data data --games N --seed S [--agent-a mcts|smart|
  random] [--agent-b ...] [--iterations K] [--worlds W] [--time-ms T]
  [--threads T] [--max-turns N] [--verbose] [--dump-game I]`. Teams come
  from `battle::sampleHiddenTeam` (the world sampler's generator port),
  each side's agent sees only a synthetic |request| + protocol stream
  (its own BattleState, its own world sampling), every turn is one
  `simulateTurn` with an rng, and post-faint / pivot replacements are the
  agent's pick (the simulator's greedy arrival is overridden). Prints the
  W-L-T record, the exact binomial p and games/min; deterministic under a
  seed with fixed iterations regardless of `--threads`. `--quick` (3 games,
  50 iterations, 2 worlds) is the `selfplay-smoke` ctest. It is a
  REGRESSION gate for search / eval / sim changes, blind to exploitability
  (humans adapt, the driver does not) and inheriting every simulator gap.
  Measured 2026-08-27: mcts-vs-mcts 100 games at 100 iterations x 2 worlds
  = 46-54 (no side bias), 22 games/min on 4 threads with a gauntlet
  sharing the CPU; ~1000 games in 45 min at those settings.
- `turn_fidelity.cpp` (Step 8) — the turn-MODEL measurement (sim-fidelity
  only bounds the calc): `turn-fidelity [-d data] [--limit N] [--verbose]
  <replay.json | dir>...` replays real games through
  `simulateTurnForced`, forcing both clicks and the log's dice (act / miss
  / |cant|, per-hit damage, Protect), and diffs HP, status, boosts,
  volatiles, faints, weather, terrain, hazards and screens against the
  log's post-turn state. Items / abilities are oracle-filled from the
  whole replay; per-field mismatch rates, an all-known slice, and the top
  causes by click pair are printed. Coverage is reported honestly (pivots
  / drags / [from] continuations / Illusion turns are skipped). Numbers:
  docs/internal/measurement-2026-08-27.md.
- `think_calibration.cpp` (Step 8) — `think-calibration <data_dir>
  [--positions N] [--fast MS] [--slow MS] [--worlds W]` runs the full
  `choose()` on the golden agent positions at two wall-clock budgets and
  reports the decision-agreement rate next to the slow-vs-slow noise
  floor (a wall-clock search is not reproducible). The 2 s-vs-6 s number
  and its verdict: docs/internal/measurement-2026-08-27.md.

## Python: tools/audit/

- `session.py` — library: grind-log parsing, replay fetch/cache (honours
  `Retry-After` on 429; a corrupt cache file is deleted for refetch),
  ratings from replays (the public rating API 404s for these accounts),
  implied strength with error bars (nan + warning for 0-win / all-win
  records, where the bisection has no solution), blown leads, loss
  taxonomy, `paired_difference` (both sides clipped to the overlapping
  battle-id window), and the shared helpers `iter_decisions(path)`
  (tolerant decisions.jsonl reader), `outcomes(log)`, `endgame_buckets`,
  `lead_buckets`.
- `test_session.py` — self-checks for the above
  (`python tools/audit/test_session.py` or `python -m pytest tools/audit`).
- `audit.py` — the standard post-session report:
  `python tools/audit/audit.py --log grind-out.txt --cache replays/
  --bot <account> [--decisions <that instance's decisions.jsonl>]`
  (`--decisions` defaults to `./decisions.jsonl`; no account name is baked in). Games with no decision
  rows get their own "no rows" length bucket instead of vanishing.
- `paired.py` — drift-free build comparison across two same-window sessions on
  two accounts (THE way to compare builds on ladder; single-session implied
  strength carries a ±50-60 Elo environment term). `--decisions-a/-b` add the
  per-side endgame conditionals over the same clipped games. Prints the
  normal-theory sd/z/p AND a bootstrap 95% CI on the difference
  (`session.paired_bootstrap` / `bootstrap_diff_ci`: games resampled per
  side, 2000 reps, vectorized bisection; `--bootstrap 0` skips,
  `--no-fetch` works offline from the caches).
- `sprt.py` — Wald sequential probability ratio test on a W/L record:
  `python tools/audit/sprt.py --wins W --losses L [--p0 0.5] [--p1 0.55 |
  --elo1 35] [--alpha 0.05] [--beta 0.05] [--plan]` or `--log <bot log>`.
  Prints `SPRT: ... -> continue|H0|H1`; exit code 0/1/2 so a wrapper can
  stop a run. Hooked into `tools/ops/run_ab.py --sprt` (pool leg stops at the 
  boundary). Boundaries are fixed by
  alpha/beta BEFORE the run: that is what makes early stopping legitimate
  (fix10 postmortem — no peeking and stopping on a spike).
- `conditionals.py` — endgame (reach<=3, 2v1-ahead, true 1v1) and lead
  (held-lead@0.7, +1-mon@t25) buckets: `pool <runDir>...` for A/B-harness
  runs, `paired --log-a --decisions-a --log-b --decisions-b` for ladder runs.

## Python: tools/ml/

- `candidate_table.py` (Step 8, plumbing for docs/internal/learning-lanes.md) —
  schema-2 decisions.jsonl -> one flat row per (decision, candidate) with
  visits / mixProb / avgScore / visitShare, the per-world columns, the
  played row and the position context; CSV or `.npz` (numpy only):
  `python tools/ml/candidate_table.py --decisions decisions.jsonl --out
  cand.csv [--stages mcts,mctsMix]`. Library: `iter_candidate_rows`,
  `group_by_decision`, `flip_rate(decisions, alt_scores)` (the decision-flip
  metric that gates both learning lanes) and `search_disagreement(rows)`
  (the per-decision weight for policy-prior attempt #3). No training here.
- `calibrate_winprob.py` — fits the logistic P(win) calibration
  (`src/bot/eval/win_prob.h`) from a decisions.jsonl:
  `python tools/ml/calibrate_winprob.py --decisions decisions.jsonl
  [--out tools/ml/calibration.json]`. Prints held-out AUC/logloss, the calibration
  curve, probability-unit threshold derivations (tera gate, sack, churn) and
  a paste-ready C++ snippet.
- The leaf-net distillation pipeline (`distill_leaf.py` / `export_leaf_net.py`,
  `src/bot/eval/leaf_eval.*`, `leaf_net.h`, `win_prob_net.h`) was removed
  from the tree in Step 2 of the 2026-08-26 master plan; lane closed by
  measurement 2026-08-09. Recoverable from branch `archive/leaf-lane`
  (5083d6134a3e553637a09e223ce6d1e634deaa42).
- `train_policy.py` / `export_policy_net.py` — the im2 imitation-policy
  pipeline, rebuilt in-repo 2026-08 after the original scratchpad scripts
  (im2_build/train/export.py) were lost. Featurization itself is the C++
  `policy-featurize` tool above (one featurizer for train and serve). Full
  retrain:

  ```
  # 1. rows -> per-candidate features + population tables (two-pass)
  build/release/policy-featurize --rows archive/ml/imitation_rows_v3.jsonl \
      --data-dir data -o policy_feats.jsonl --tables policy_tables.json

  # 2. listwise-softmax training of the 47-32-1 scorer (numpy only)
  python tools/ml/train_policy.py --features policy_feats.jsonl \
      --out policy_model.npz

  # 3. regenerate the header (write to a SCRATCH path first)
  python tools/ml/export_policy_net.py --model policy_model.npz \
      --tables policy_tables.json --features policy_feats.jsonl \
      --out policy_net_new.h
  ```

  Verify by copying the new header over `src/bot/eval/policy_net.h`, then
  build + ctest (policy-prior-test pins the C++ forward pass against the
  header's regenerated kTestInputs/kTestOutputs; its golden prior pins
  auto-skip on a non-shipped net). Reconstruction benchmark 2026-08-18 on
  archive/ml/imitation_rows_v3.jsonl: held-out top-1 0.329 / top-3 0.631 vs the
  shipped header's 0.318 / 0.628. The shipped net only changes after a
  pool gauntlet + paired validation (CLAUDE.md methodology) — do not
  overwrite `policy_net.h` outside such a round. Retraining on more data
  alone was measured -46 Elo (paired v5): change the objective, not the
  volume.

## tools/ops/, tools/data/, tools/js/

Matches and frozen builds: `ops/README.md`. Game data and replays:
`data/README.md`. `js/gen_sample.js` samples Showdown's own team generator and
`js/simcheck.js` prints server-derived damage vectors.
