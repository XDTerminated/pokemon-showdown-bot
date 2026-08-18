# tools/

Offline tooling. Everything here used to live as copy-pasted per-session
scripts in the Claude session scratchpad; consolidated 2026-08 with
parameterized paths.

## C++ (built by CMake)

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

## Python: tools/audit/

- `session.py` — library: grind-log parsing, replay fetch/cache, ratings from
  replays (the public rating API 404s for these accounts), implied strength
  with error bars, blown leads, loss taxonomy, `paired_difference`.
- `audit.py` — the standard post-session report:
  `python tools/audit/audit.py --log grind-out.txt --cache replays/`
- `paired.py` — drift-free build comparison across two same-window sessions on
  two accounts (THE way to compare builds on ladder; single-session implied
  strength carries a ±50-60 Elo environment term).

## Python: tools/ml/

- `distill_leaf.py` / `export_leaf_net.py` — the leaf-net distillation
  pipeline (decisions.jsonl -> npz -> src/bot/eval/leaf_net.h with parity
  vectors). Lane closed by measurement 2026-08-09; kept as the template for
  any future eval-side attempt (bar: bench-structure features + decision-flip
  offline metric).
- `train_policy.py` / `export_policy_net.py` — the im2 imitation-policy
  pipeline, rebuilt in-repo 2026-08 after the original scratchpad scripts
  (im2_build/train/export.py) were lost. Featurization itself is the C++
  `policy-featurize` tool above (one featurizer for train and serve). Full
  retrain:

  ```
  # 1. rows -> per-candidate features + population tables (two-pass)
  build/release/policy-featurize --rows ml/imitation_rows_v3.jsonl \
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
  ml/imitation_rows_v3.jsonl: held-out top-1 0.329 / top-3 0.631 vs the
  shipped header's 0.318 / 0.628. The shipped net only changes after a
  pool gauntlet + paired validation (CLAUDE.md methodology) — do not
  overwrite `policy_net.h` outside such a round.
