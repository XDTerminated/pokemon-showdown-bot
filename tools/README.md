# tools/

Offline tooling. Everything here used to live as copy-pasted per-session
scripts in the Claude session scratchpad; consolidated 2026-08 with
parameterized paths.

## C++ (built by CMake)

- `replay_extract.cpp` — replay JSONs -> imitation-learning rows (schema 2:
  full-roster bench, forced-switch flags).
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
- The im2 imitation-policy pipeline (training data via replay-extract, then
  build/train/export to src/bot/eval/policy_net.h) predates this consolidation;
  its scripts live in the session scratchpad history. Reconstruct from
  policy_net.h's header comment if a retrain is ever needed — or better,
  port them here first.
