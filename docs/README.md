# docs/

Public documentation:

- `pipeline.md` — the per-turn decision pipeline: forced situations, the
  heuristic stages, the exact endgame solvers, the MCTS over sampled opponent
  worlds, and how the root policy is mixed and emitted.
- `gates.md` — the `gate_*` config switches: which heuristic stage each one
  controls and the experimental features behind the default-off flags.
- `neural-net-plan.md` — the staged plan for a learned evaluation and policy,
  with the bar each stage has to clear.
- `known-gaps.md` — what the simulator, opponent model and agent do not model
  (by design or still open).
- `randbats-generation-rules.md` — how the random-battle set generator builds
  teams, as ported into the opponent model.

`docs/internal/` (git-ignored) holds the project's working notes: plans,
audits, measurement ledgers and golden pins.
