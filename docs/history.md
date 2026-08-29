# History — lineage, resolved ledger items, measurements

Everything that used to sit in CLAUDE.md's status ledger and lineage,
moved here by master plan Step 5 (2026-08-27). CLAUDE.md keeps only the
rules that are still live and the ONE open item; this file is the record.
Nothing here is a plan — see `docs/master-plan-2026-08-26.md` for that.

## Champion timeline (one dated table)

| Date | Champion | Why | Ladder evidence |
|---|---|---|---|
| ≤2026-08-11 | fix15G → fix22 | stay-streak prior (fix15, +73 Elo vs fix12 at p=0.005, ~1250 games) + PP tracking + search-retry | fix15 is the only paired-validated gain before fix28 |
| 2026-08-16 | fix23 | stochastic 1v1 solver; paired v3 vs fix22 null overall (−6 Elo, p=0.816), 1v1 conversion 33% vs 17% (p≈0.07) | promoted as a no-downside superset |
| 2026-08-18 | fix25 | 2v1/1v2 solver scope + Protect enumeration (on fix24, the 28 review fixes); paired v4 vs fix23 +16 Elo (p=0.52), three endgame conditionals aligned | promoted |
| 2026-08-25 | fix28 | MCTS root regret-matching mix; paired v6 vs fix25 **+57 Elo (z=+2.22, p=0.027)** | the first significant paired win since fix15 |
| 2026-08-26 | fix29 | base engineering on fix28 (login retry, room erase, Pressure PP); gauntlet 30-30 / 33-27 | champion for one day, never ladder-validated alone |
| 2026-08-26 | fix30 | the deep-audit tree (docs/audit-2026-08-26.md); gauntlet 31-24 vs fix29, 31-28 vs fix28 | champion 2026-08-26 to 2026-08-28; validated as the B side of paired run #1 |
| 2026-08-28 | fix32 | master plan Steps 0-3 + 8 (correctness one-liners, Phase 0, state tracking, evidence + generator port + weighted worlds, sim volatiles + loader, measurement tools); gauntlet 31-29 vs fix30, 32-28 vs fix28 | **champion.exe = botFix32.exe** (git 67ff798, SHA-256 prefix 20D46AE0906A); paired run #1 vs fix30 pooled +94 Elo, CI [+45, +143], p=0.0002 over 387/411 games (docs/paired-runs.md) — the first paired ladder verdict since fix28 and the first 1500+ implied strength |
| 2026-08-27 | (fix32 candidate) | fix31 + Step 3 + Step 8; gauntlet leg 1 vs fix30 started | the one open item (CLAUDE.md "Current state") |

Champion-in-waiting rule that produced this table: a binary is promoted on
a passed gauntlet plus either a positive paired headline or a superset
argument with aligned conditionals; a p > 0.05 headline alone never
promotes.

## Binary lineage (`ab/bin/`)

Hashes are `showdown-bot --version` output (git hash the binary was
built from) where recorded; older entries predate that and carry SHA-256
prefixes or nothing. Twenty pre-fix15 binaries (botFix.exe … botFix14,
botOld/botNew/botA/botB, botChampNoTimer) are also in `ab/bin/` and are
not part of any claim below.

- **fix15G**: stay-streak prior (the validated strength gain). The CLAUDE.md
  entry also named a "pickGuard"; no identifier of that name exists in the
  tree (code-quality review 2026-08-26) — treat it as a lost session alias
  for the switch-candidate guard in `pickSwitch`.
- **fix19**: + Knock Off 1.5x, Facade, Acrobatics itemGone, Triple Axel/Kick.
- **fix21**: + opponent PP tracking, [from]-source discrimination, Ditto
  sampleWorld fix, decision-log `called`, review fixes.
- **fix22**: + search-retry (rate-limited /search recovery) + gated leaf net
  (the leaf lane, later removed — see closed lanes).
- **fix23**: + stochastic 1v1 endgame solver. Champion 2026-08-16 to
  2026-08-18. (`botFix23r.exe` is a later rebuild, not part of the v3
  measurement.)
- **fix24**: + the 28 deep-review bug fixes (docs/archive/review-2026-08-11.md).
  Gauntlet PASSED 2026-08-16: 28-32 vs fix23 (p=0.70), 30-30 vs fix21
  (p=1.0) — both even, cleared as the base for the next feature round.
- **fix25**: + 2v1/1v2 stochastic solver scope + Protect-success enumeration
  (on fix24). Champion 2026-08-18 to 2026-08-25.
- **fix26**: long-game cleanup term via the sweep census — NULLED and
  reverted (26-34 vs fix25, 29-31 vs fix23, conditionals negative; git
  3b20054). Kept as `botFix26.exe` for the record.
- **fix27**: fix25 + policy_net v4 (retrained on 5000 replays) — REJECTED,
  paired v5 −46 Elo. Header reverted.
- **fix28**: + MCTS root regret-matching equilibrium mix (commit f0928fe, on
  fix25). Champion 2026-08-25 to 2026-08-26 (gauntlet 34-26 vs fix25
  p=0.37, 32-28 vs fix23 p=0.70; mixed-pick rate 11.5%).
- **fix29**: + |nametaken| login retry with backoff (`net::LoginRetry`,
  60 s doubling to a 600 s cap, `login_retry_max` default 24 ≈ 3.5 h),
  finished-room erase + `closedRooms_` tombstone in battle_manager,
  Pressure's 2x opponent-PP drain. No strength thesis. Gauntlet PASSED
  2026-08-26: 30-30 vs fix28, 33-27 vs fix25; search-mix 12.5%/13.9%.
  Hash prefix 04AE4A0A8CF8.
- **fix30**: the 2026-08-26 deep-audit tree (calc rewrite in 4096 fixed
  point, `runTurn()` unification, solver hpUncertainty, MCTS child keying on
  actives, agent guards, opponent-model role sampling, battle_state /
  manager fixes). Gauntlet PASSED 2026-08-26: 31-24 vs fix29 (p=0.42),
  31-28 vs fix28 (p=0.79; runs 20260826-122101, 20260826-133059); search-mix
  14.3%/13.3%, zero choose() exceptions. **Champion** (SHA-256 prefix
  5C3BDFD6372D).
- **fix31** = `botFix31.exe` (git b3143f4, SHA-256 prefix F829BEC96E54):
  Step 1 correctness one-liners (calc M1-M4 + MEDIUM calc, sim S3/S4/S11/
  S20/S22/M5-M7, agent S1/S12/S15) + Step 2 Phase 0 (candidate-table log,
  DecisionReadout, schema 2, parallel worlds, gate flags, RootContext/
  EvalScale, leaf lane removed, seed key, golden-replay). sim-fidelity
  envelope 0.947 (was 0.938), all-known slice 0.956. Gauntlet leg 1 vs
  fix30: run-20260826-212338 26-34 + run-20260827-005231 27-33 = **pooled
  53-67 (44.2%, p=0.24)** — under the pre-declared 45% line, so NOT cleared
  on its own (not significant either; endgame conditionals identical:
  2v1-ahead 82%/82%, 1v1 50%/50%). Superseded by fix32; if fix32 also reads
  negative, bisect fix31 (S1 world-local Choice lock first, then the M2/M3
  calc chains, then the data refresh).
- **fix32** = `botFix32.exe` (git 67ff798, SHA-256 prefix 20D46AE0906A),
  built 2026-08-27: fix31 + all of Step 3 (step3/state 4f2da80, step3/
  evidence 1a25993, step3/sim 67ff798) + Step 8 (e1cba18). Gauntlet leg 1
  vs fix30 in progress; sim-fidelity re-run pending; paired run #1 vs fix30
  owed.

## Paired runs (the real judge)

All on the two guest accounts, same time window, `concurrent_battles: 2`,
~400 games/side; implied strengths from replay opponent ratings; the
difference cancels the ±50-60 Elo session environment term.

| Run | Date | A (376) | B (377) | Headline | Conditionals |
|---|---|---|---|---|---|
| v3 | 2026-08-16 | fix23 | fix22 | A 1332±18, B 1338±18, **−6 Elo, p=0.816** (null) | 1v1 conversion 33.3% [18/54] vs 17.4% [8/46], p≈0.07; reach 13.4%/11.5% |
| v4 | 2026-08-18 | fix25 | fix23 | A 1350±18, B 1333±18, **+16 Elo, p=0.515** | reach≤3 40.2% vs 33.7%, 2v1-ahead 66.7% vs 58.7%, 1v1 36.2% vs 28.0% |
| v5 | 2026-08-20 | fix27 | fix25 | A 1339±18, B 1385±18, **−46 Elo, z=−1.80, p=0.073** (rejected) | ≥15-decision games 45.3% vs 52.2% in pool |
| v6 | 2026-08-25 | fix28 | fix25 | A 1356±18, B 1299±18, **+57 Elo, z=+2.22, p=0.027** | ladder mixed-pick 15.1% |
| #1 | owed | fix32 | fix30 | — | endgame + lead conditionals (`tools/audit/conditionals.py paired`) |

Fragmentation notes: v5 ran across 5 attempts (out8-out12; network outage
and machine sleep), v6 across 3 stretches (out13+out15+out16 /
out13+out14+out16). Overnight runs need machine sleep disabled; hung bots
after wake need killing; nametaken ghosts clear in ~5-90 min (the bot now
retries in-process — fix29). From Step 8 on, `tools/ops/paired-run.ps1`
appends each run's row to `docs/paired-runs.md`.

Pool gauntlets (2 legs × 60 vs recent champions, `ab/run-ab.ps1`) are the
regression gate before a ladder run; results per binary are in the lineage
above. fix28 read even in the pool and +57 on the ladder: exploitability
changes show against adapting humans, not against a fixed bot.

## Resolved ledger items (chronological)

1. **Paired run v3 (2026-08-16)** — fix23 vs fix22, ~400/side across 4
   attempts (out3-out6). Overall null; 1v1 conversion favours fix23. A ~16pp
   gain in a 13% bucket ≈ 14 Elo, inside the run's sd 25 — conditional and
   headline consistent. fix23 promoted as the superset.
2. **2v1/1v2 solver extension = fix25 (2026-08-18)** — solver scope widened
   to ≤3 living mons + Protect-success enumeration (fixed a fix23 gap:
   damage sailed through Protect in forced mode; mutation-tested). Gauntlet:
   leg 1 vs fix23 33-27 pooled (17-19 + 16-8; runs 20260816-215112,
   20260818-000624), leg 2 vs fix21 33-27 (run 20260818-002701). Pool
   conditionals: 75% (30/40) of ≤3-mon endgames, 2v1-ahead 89.7% (26/29).
   Paired v4 positive headline + three aligned conditionals → promoted.
3. **Long-game weakness mined (2026-08-18)** — docs/longgame-mining-2026-08-18.md.
   ~Half the headline was forfeit-asymmetry selection (wins end early by
   opponent forfeit, losses run long). Real mechanisms, ranked: opponent
   setup converting while we are ahead (~4-5% of games), leads not
   discounted for hidden mons + banked tera (~2-3%), multi-mon cleanup
   misevaluation (~1-1.5%). fix26 (census-side cleanup term) NULLED; the
   next attempt must live OUTSIDE the census (its value feeds the >80
   band-collapse and sack gates). Mechanisms remain valid and unaddressed.
   Also open: never-ahead grinds (12% of games at 7.5% WR) are decided
   turns 2-10 — early-game mining wanted.
4. **im2 pipeline rebuilt in-repo (2026-08-18)** — shared C++ featurizer
   (`src/bot/eval/policy_features.*`, one implementation for live inference
   and `tools/policy_featurize`) kills train/serve skew by construction;
   `tools/ml/train_policy.py` + `export_policy_net.py` complete the loop.
   Refactor golden-pinned bit-identical; retrained-on-v3 net 0.329/0.631
   held-out vs shipped 0.318/0.628. The agent-test "flake" at 1814 was a
   stale pre-fix25 fixture (2-ours-vs-1-theirs belongs to the stochastic
   solver), fixed.
5. **fix27 rejected (2026-08-20)** — fix25 + policy_net v4 (5000-replay
   corpus, held-out 0.338/0.645). Gauntlet MIXED (32-28 vs fix25; 55-65
   pooled vs fix23, one game above the 45% block line); paired v5 −46 Elo.
   Header reverted, golden pins re-verified byte-original; tooling and
   corpus stay. Lesson (memory `policy-net-offline-accuracy-trap`): +2pp
   held-out imitation accuracy from 2.5x data made the PRIOR WORSE in play
   — change the objective (search-disagreement weighting, rating
   conditioning), not the data volume. Pre-registered rules for attempt #3:
   docs/learning-lanes.md.
6. **fix28 = fix25 + MCTS root regret matching (2026-08-25)** — the root's
   joint child table solved by RM+ into an equilibrium mix per world,
   world-averaged (policies, not values), sampled with a 0.10 floor in
   place of the 0.75-of-best visit band; >80-census collapse and downstream
   gates unchanged. Sanity metric: "search mix" tag rate expected 5-15%;
   >40% means the sparse joint table is noise-dominated. Paired v6 +57 Elo
   → promoted. The exploitability thesis held on the ladder after reading
   even in the pool.
7. **Base engineering (2026-08-25) = fix29** — bot-side |nametaken| retry
   (exit-on-nametaken had cost 5 restarts across v5/v6), re-/trn with a
   fresh assertion from the main loop, live-verified against a same-name
   ghost; `battles_` growth fixed with a |deinit| erase + tombstone;
   Pressure's 2x PP drain (our announced ability tracked from |-ability|,
   `moveUsesPressured` ledger, `targetsSelfOrAlly` dex flag; mutation-tested
   both halves). Gauntlet passed, promoted as base.
8. **Deep audit (2026-08-26) = fix30** — nine parallel reviewers, ~250
   findings, fixed on `audit/brain` + two side branches
   (docs/audit-2026-08-26.md). Headline mechanics that were simply wrong:
   Freeze-Dry vs Water 0.5x, poison 1/16, Rapid Spin never clearing
   hazards, Intimidate blocked by Unaware, the tera 60-BP floor on
   Population Bomb (3x), MCTS child nodes indexing another active's move
   list after a KO, a reconnect replaying the whole log into the live
   state, an uncaught exception in choose() ending the grind. Promoted on
   its gauntlet; the largest behaviour change since fix15, ladder
   validation still owed (folded into fix32's paired run #1).
9. **The four audits + master plan (2026-08-26)** — architecture review
   (F1-F9, Phases 0-4), code-quality review (Q1-Q20), state audit
   (S1-S22 + LOW), mechanics audit (M1-M9 + MEDIUM/LOW) closed by
   docs/master-plan-2026-08-26.md, every finding assigned to one step.
10. **Step 0 repo hygiene (2026-08-26)** — eight commits: audit docs
    committed; ~500 MB JSONL untracked into `archive/`; `.gitattributes` /
    `.editorconfig` / `.clang-format` + one formatting-only commit;
    `BOT_WERROR` option; `--version` from the git hash; data-age warning;
    audit/ops tooling defaults; `gen9randombattle.json` rebuilt from
    sets.json + pkmn items (the audit's 6 stale levels + 6 merged movepools)
    with a monthly refresh script. NOT done: the Task Scheduler
    registration itself (`scripts/schedule-update-data.ps1` needs a human
    run once).
11. **Step 1 fix31 one-liners (2026-08-26)** — three worktree agents
    (step1/sim, step1/agent, step1/calc, merged by 5083d61), every item
    unit-checked + mutation-tested; sim-fidelity envelope 0.947.
12. **Step 2 Phase 0 (2026-08-26)** — branch step2/phase0 (merged f017ebe):
    candidate-table log / DecisionReadout / schema 2, parallel worlds
    (8 threads = ~58% of serial iterations, so `search_threads` ships as 1
    — b3143f4), gate flags (docs/gates.md), RootContext/EvalScale, leaf lane
    removed, seed key + golden-replay tool.
13. **Step 3A state tracking (2026-08-27, step3/state 4f2da80)** —
    BattleState tracks what the log exposes: S18 timers (Taunt/Encore/Yawn/
    tox/sleep/Salt Cure/recharge, screens/Tailwind/weather/terrain/Trick
    Room remaining turns), the stored Request + our PP ledger, root import
    of all of it; S16/S7/S17 (`SimMon::fullMoves`), protocol LOW items, S10
    drag/cant records. Population rates re-measured
    (docs/profile-rates-2026-08-26.md, constants unchanged); 17 mutations
    all caught.
14. **Step 3B evidence + generator model (2026-08-27, step3/evidence
    1a25993)** — S5/S6/S8/S9/S13/S14 evidence fixes; `drawRoleMoves` is the
    generator's own moveset builder (teams.ts port, `gen::Builder`);
    `sampleHiddenTeam` carries randomTeam's constraints + family weights;
    per-role ability table `data/gen9_role_abilities.json`
    (tools/gen_sample.js); weighted worlds (`RootContext::worldWeight` →
    the root's mix average). Sampler validation
    (docs/sampler-validation-2026-08-26.md): 8 of 147,200 drawn sets outside
    the generator's pair table (0.005%, one Raichu pair at the oracle's
    noise floor), zero M9 predicate violations.
15. **Step 3C simulator volatiles + loader (2026-08-27, step3/sim
    67ff798)** — Substitute HP pool (S2/M8), Heal Block / Throat Chop /
    Outrage lock+fatigue / partial trapping / Meteor Beam charge / Magic
    Bounce, S21 Imposter snapshot-restore + Baton Pass volatile set +
    hpUncertainty reset, contact/on-hit/absorb/Soul-Heart/Battle Bond/
    Harvest/Embody Aspect abilities + trapping in `legalActionsFor`,
    screen-breakers / Ice Spinner / Ceaseless Edge / Stone Axe / Encore
    override / Rage Fist / Endeavor / Counter / Mirror Coat / Beat Up /
    Tantrum / Lash Out / Fickle Beam, sim-enforced Choice/Encore/rampage/
    charge locks + MCTS `legalityKey`, `heldItem()` on Combatant, loader
    flags + per-role evs/ivs + role-aware `estimateRandbatsStats`. Eight
    commits, each unit- + mutation-tested. Deliberate non-coverage:
    docs/known-gaps.md.
16. **Step 8 measurement infrastructure (2026-08-27, e1cba18)** —
    `selfplay` (full-game driver, `selfplay-smoke` ctest), `turn-fidelity`
    (91.6% of corpus turns reconstructible, 77.2% exact),
    `think-calibration` (2 s vs 6 s agreement 95% vs a 67.5% reseed noise
    floor → a 2 s pool leg is a valid regression gate for non-search
    changes), `tools/audit/sprt.py` + bootstrap CI in paired.py,
    `tools/ops/paired-run.ps1`, `tools/ml/candidate_table.py` +
    docs/learning-lanes.md. Numbers: docs/measurement-2026-08-27.md.
17. **The 2500 question** (asked, answered honestly): not reachable with
    this architecture. 1375→~1600 = the current loop; beyond ~1900 =
    self-play RL (imperfect-info + simultaneous-move — CFR-style, not
    vanilla AlphaZero). Revisit only after the incremental loop visibly
    flattens WITH correct (paired) measurement. The architecture review's
    "On the RL question" names the three prerequisites (fast env, candidate
    log, turn-model fidelity) — all three now exist after Steps 2 and 8.

## Measured baselines

- **1v1 endings**: 13.2% of games; 35.8% WR pre-fix23; paired v3 33% vs 17%
  (fix23 vs fix22); paired v4 36% vs 28% (fix25 vs fix23). The three
  phrasings are the same lineage at three dates.
- **Endgame reach**: ~33-40% of ladder games reach ≤3 living mons; 2v1-ahead
  WR 67.4% pre-fix25, 66.7% vs 58.7% in paired v4, 82%/82% in the fix31 pool
  leg.
- **Blown leads**: ~19-25% of games with pwin ≥ 0.7 per session; 45%
  collapse rate in long games that were ahead (vs 14% in short games —
  selection caveat).
- **Long games**: raw "25+ turns ≈ 25-34% WR" is HALF selection artifact
  (60.5% of wins end by opponent forfeit/inactivity, 0% of losses). The
  position-conditioned residual is ~10pp. A +1-mon lead at turn 25 converts
  only 41% (even 32%, +2 → 71%). Never use raw length-bucketed WR (memory
  `forfeit-asymmetry-selection`).
- **Search-mix rate** (regret-matching pick ≠ visit-best): 11.5% (fix28
  pool), 15.1% (v6 ladder), 12.5-14.3% (fix29/fix30 pools), 16.0% (fix31
  pool). Window 5-15%; >40% = noise-dominated table.
- **Damage model** (tools/sim-fidelity): envelope containment 0.886
  (pre-fix30 calc), 0.938 (fix30), 0.947 (fix31); all-known slice 0.956;
  median error ~1.5-2.3pp. Three past artifacts (post-faint attribution,
  Trick items, KO clipping) each made the bot look broken when it wasn't —
  all fixed in-tree.
- **Turn model** (tools/turn-fidelity, first measured 2026-08-27 on fix31):
  77.2% of reconstructible turns exact on every field; HP mismatch 6.94%,
  boosts 3.56%, weather 2.04%, status 1.56%.
- **Ladder level**: ~1330-1440 implied strength depending on the week; the
  same binary measured 1375 and 1439 (p=0.013). Best human randbats GXE is
  ~94% — "never loses to weaker players" does not exist in this format.
- **Pool resolution**: 60 games ≈ ±12% WR; ~55-70 games/h at 6 s
  (~180 games/h at the calibrated 2 s).

## Closed by measurement (do not reopen without new evidence)

Verdict files live in auto-memory
(`C:\Users\sgupt\.claude\projects\c--ProgramFolder-pokemon-showdown-bot\memory\`).

- **Compute scaling** (memory `compute-saturation-verdict`, 2026-08-06):
  12 s vs 6 s 27-33, 16 vs 8 worlds 32-28, 24 vs 8 worlds 30-30 — 62-58
  combined, noise. Also **adaptive time** (built, removed the same period).
  Caveat recorded by the architecture review: this measured more *time* on
  the string-keyed state, never more *nodes per unit time*; Step 6 (POD
  state) is the experiment it never ran, and parallel worlds measured ~58%
  of serial iterations on 8 threads (contention), so the shipped default
  stays serial.
- **Static position→P(win) eval** (memory `static-value-model-dead-end`,
  2026-08-05): three rigorous attempts; cannot beat search + eval.
- **Leaf distillation** (memory `leaf-distillation-null`, 2026-08-09):
  net+eval tracked search values at sd 60 vs 93 offline (R² 0.935), null in
  play — the correction a net learns from root values is what search adds
  by depth. Eval-side lane closed 4x. REMOVED from the tree in Step 2;
  branch `archive/leaf-lane` = 5083d6134a3e553637a09e223ce6d1e634deaa42.
  Bar for reopening: bench-structure features + a decision-flip metric.
- **Policy-net retraining on more data** (memory
  `policy-net-offline-accuracy-trap`, paired v5): −46 Elo despite +2pp
  held-out accuracy. Attempt #3 needs a changed objective and the
  decision-flip gate (docs/learning-lanes.md).
- **Randbats item-rule port**: `role.items` IS complete (verified 101/102);
  the "gain" from porting the generator's item rules was a measurement bug.
  Do not re-port.
- **Ladder environment drift** (memory `ladder-environment-drift`): the
  ±50-60 Elo session term; only paired runs compare builds.
- **The ML pipeline plan of 2026-08-02** (memory `ml-pipeline-plan`): its
  stages are done or closed — calibration shipped (`win_prob`), the
  imitation prior shipped (im2, 47 features), the value head / leaf net
  closed, the A/B harness and endgame solvers shipped, adaptive time and
  compute closed, behaviour reading shipped as `OpponentProfile` +
  stay-streak. What survives of it is docs/learning-lanes.md.

## Comment provenance

The session/game provenance that used to live in source comments ("S25
seq230", "the 9-HP Moltres", "was 200k" …) is being moved out of the code
by master plan Step 4 on branch `step4/quality`. If that branch produced
`docs/history-provenance.md`, it is the companion of this file; otherwise
git blame on the commit that removed each comment is the record.

## Where the raw data lives

- `archive/decisions-sessions22-37.jsonl` (git-ignored; history before
  commit 3293d0d still has it) — every decision of every single-bot ladder
  session on the main account (~130k rows); `archive/ml/imitation_rows*.jsonl`
  likewise. Paired-run decisions are NOT in it (each instance writes its
  own `decisions.jsonl`).
- The 2026-08 session scratchpad
  `C:\Users\sgupt\AppData\Local\Temp\claude\c--ProgramFolder-pokemon-showdown-bot\e650a5f2-53e7-45f5-a484-14c9035cd74e\scratchpad\`:
  `grind-out22.txt` … `grind-out37.txt` (per-session stdout), `r33-*` …
  `r37-*` replay caches, `acctA\` / `acctB\` paired-run homes (`grind.json`,
  `out*.txt` / `err*.txt` per attempt — v3 = out4, v4 = out7, v5 = out8-12,
  v6 = out13-16 — `pid`, own `decisions.jsonl`, `replays\`), `sNN_*.py` /
  `im2_*.py` / `s38_*` pre-consolidation scripts (superseded by `tools/`),
  `s38_model.npz` (the leaf net). A new Claude session gets a different
  scratchpad; treat this path as a historical archive.
- `ab\logs\run-<stamp>\` — every pool A/B (`botA/B-out.log`, per-side
  working dirs with configs + decisions, server logs).
