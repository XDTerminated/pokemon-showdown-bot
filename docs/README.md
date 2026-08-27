# docs/ — index

Status: **live** = kept current, edit in place; **plan** = the agreed
programme, edited only to record progress; **measurement record** = a
dated readout, never edited except for link fixes; **historical** = frozen
under `archive/`, annotated, do not plan from it.

| File | What it is | Status |
|---|---|---|
| `pipeline.md` | The full per-turn decision pipeline: stages 1-8 with their `Stage` ids and `gate_*` switches, the internal game model's three modes, opponent modeling | live |
| `known-gaps.md` | The single list of what the sim / calc / solvers / state / model / agent do not do, by subsystem, each line "by design" or "open" | live |
| `history.md` | Champion timeline, binary lineage (fix15G → fix32 with hashes), every resolved ledger item, paired runs v3-v6, measured baselines, closed-by-measurement verdicts, where the raw data lives | live (append-only) |
| `gates.md` | The nine `gate_*` config switches, what `false` does, and the pre-registered off-experiments | live |
| `paired-runs.md` | One row per paired ladder run, appended by `tools/ops/paired-run.ps1` (created on first use) | live (append-only) |
| `learning-lanes.md` | The two gated learning experiments (opponent-set posterior, policy-prior attempt #3) with their pre-registered decision rules; plumbing only | plan |
| `master-plan-2026-08-26.md` | Steps 0-8 closing the four audits; every finding assigned to one step; validation policy and timeline | plan |
| `architecture-review-2026-08-26.md` | Findings F1-F9 and the ranked Phases 0-4 (POD state, belief state, shared tree, measurement); the node-rate caveat on the compute-saturation verdict | measurement record |
| `code-quality-review-2026-08-26.md` | Q1-Q20 cleanups + long tail; the docs section that this restructure closed | measurement record |
| `state-audit-2026-08-26.md` | S1-S22 + LOW: game-state correctness (pre-Step-3 list) | measurement record |
| `mechanics-audit-2026-08-26.md` | M1-M9 + MEDIUM/LOW: mechanics fidelity vs the vendored server (pre-Step-1/3 list) | measurement record |
| `audit-2026-08-26.md` | The deep-audit fix round that became fix30, by subsystem; what was deliberately left alone | measurement record |
| `measurement-2026-08-27.md` | Step 8 readout: selfplay throughput, turn-fidelity numbers, SPRT/bootstrap, the 2 s think-time calibration | measurement record |
| `sampler-validation-2026-08-26.md` | The opponent-model sampler vs 180,000 generator sets after the `gen::Builder` port (0.005% impossible sets) | measurement record |
| `profile-rates-2026-08-26.md` | Population pivot/setup/status rates re-measured under the `called` definition; constants unchanged | measurement record |
| `longgame-mining-2026-08-18.md` | The forfeit-asymmetry correction and the ranked long-game mechanisms; the nulled fix26 attempt | measurement record |
| `randbats-generation-rules.md` | Generator facts from the Smogon threads that feed opponent modeling; most are now implemented in `sampleHiddenTeam` / `gen::Builder` | reference |
| `archive/ROADMAP.md` | The pre-round-1 roadmap, annotated DONE / CLOSED / OPEN | historical |
| `archive/strategy.md` | Pre-MCTS strategy research; the sources and high-ladder takeaways still have value | historical |
| `archive/round1-plan.md` | The original MCTS-DUCT + sampled-worlds build plan | historical |
| `archive/review-2026-08-11.md` | The 36-finding review that became fix24, all items now disposed | historical |

Other docs: `../CLAUDE.md` (the rules + the one open item), `../README.md`
(build / run / config), `../tools/README.md`, `../tools/ops/README.md`,
`../ml/README.md`. Auto-memory (the closed-lane verdicts) lives outside the
repo at `~/.claude/projects/c--ProgramFolder-pokemon-showdown-bot/memory/`.
