# Commit map — history rewrite of 2026-09-07

On 2026-09-07 the four regenerable JSONL files that Step 0 had untracked
(`decisions.jsonl`, `ml/imitation_rows{,_v3,_v4}.jsonl`, 55-222 MB each)
were purged from ALL history with `git filter-repo --invert-paths` so the
repo could be pushed to GitHub (100 MB hard limit). The pack shrank from
468 MB to 2 MB. Every commit hash changed; the working copies of the data
live in git-ignored `archive/`, and `C:\ProgramFolder\psb-git-backup` holds
the pre-rewrite `.git`.

**Binaries built before this date (`ab/bin/botFix31..36.exe`) embed the OLD
hash in `--version`.** This table maps every hash cited in CLAUDE.md and
docs/ to its rewritten id (full map: `.git/filter-repo/commit-map` in the
backup).

| old (as cited) | new | subject |
|---|---|---|
| 09484dc | 6b4dabd1f90e | search: audit round — simulator rewrite, solver honesty, MCTS child ke |
| 1a25993 | 74c474dcaf45 | merge step3/evidence: S5 S6 S8 S9 S13 S14 evidence consistency, M9 gen |
| 1bcec6c | 9a7274dc4ef2 | docs/gates.md: combined gKO+finish-rules-off leg 34-26 — fix36 candida |
| 3293d0d | b8164aa3d764 | repo: untrack the ~500 MB of regenerable JSONL, ignore decisions.jsonl |
| 3b20054 | ac8f3c5d834c | Revert "Sweep census: uncontested cleanup kills of crippled bench mons |
| 3f27bcf | 27afca8e92e5 | step7/tree: measurement hooks — run-ab -ExtraConfigA/B, selfplay --gat |
| 43261c8 | 2819a6160b8b | merge round2/solver-hidden: gate_solver_hidden — stochastic solver per |
| 4f2da80 | 73e5f93fadfb | merge step3/state: BattleState tracks what the log exposes (S18 timers |
| 5083d61 | ce7c9be2975b | merge step1/calc: M1-M4 calc chains, breakable-only Mold Breaker, calc |
| 67ff798 | 55746cf3ffd7 | merge step3/sim: Substitute HP pool, volatiles, Imposter snapshot, rea |
| 8358fc5 | 13979959852f | merge step4/quality (pass 2): moveFails shared, DamageContext factorie |
| 8b7402c | f0127ac05e24 | promote fix32 to champion: paired run #1 vs fix30 pooled +94 Elo (CI [ |
| 8d585f7 | 3bdfdc902800 | agent + opponent model: audit round — shortcut guards, root imports, s |
| accdafc | ed932dda7bbf | calc: audit round — sim-faithful modifier chains and 30 mispriced mech |
| af56056 | 739a1fccb399 | CLAUDE.md: handoff cleanup — fix29 superseded, historical ledger items |
| b3143f4 | 2554927a3d68 | config: search_threads defaults to 1 (serial) — parallel worlds stay o |
| bb000ec | be645e531a1f | merge step7/tree: replacement/pivot as tree decisions (gate_tree_repla |
| c34446c | 48fe5fec38e7 | CLAUDE.md: ledger — Step 1 + Step 2 done (fix31 = 2554927), gauntlet l |
| d761949 | 2df308ccd2a4 | merge fix36/defaults: gate_gko, gate_finish_rule, gate_finish_discipli |
| e1cba18 | e47852b9a7c6 | merge step8/measurement: selfplay + turn-fidelity tools, SPRT/bootstra |
| eb2b6b3 | ea3319e9d7dd | belief: adapt OpponentBelief + belief-eval to the POD symbols (Type/St |
| f017ebe | c3a32930e17a | merge step2/phase0: Architecture Phase 0 (candidate-table log, paralle |
| f0928fe | 8220249c882f | MCTS root: regret-matching equilibrium mix replaces the 0.75-of-best b |
