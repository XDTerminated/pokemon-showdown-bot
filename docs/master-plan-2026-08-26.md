# Master plan — closing the four 2026-08-26 audits

Source documents (all in `docs/`): `architecture-review-2026-08-26.md`
(A-findings F1-F9, Phases 0-4), `code-quality-review-2026-08-26.md`
(Q-items 1-20 + long tail), `state-audit-2026-08-26.md` (S1-S22 + LOW),
`mechanics-audit-2026-08-26.md` (M1-M9 + MEDIUM/LOW lists). Every finding
in those four docs is assigned to exactly one step below; the coverage
table at the end is the checklist.

Principle: **correctness first, then the cheap infrastructure that makes
measurement fast, then behaviour-preserving cleanup, then the structural
rebuild.** Refactors get golden-pinned against current behaviour, so the
semantics must be right before the representation is frozen.

## Validation policy (stated once; applies to every step)

| Check | Cost | When |
|---|---|---|
| Build warning-free + `ctest` (9 suites) | ~1 min | after every change — free |
| Unit check for the change | minutes to write | every decision-logic change (a check that passes before AND after a fix pins nothing) |
| Mutation test (invert the change → a named check fails, restore byte-exact) | ~1 min, once | once per decision-logic change, when its check is written |
| `sim-fidelity` re-run (oracle-complete slice) | ~5 min | once per calc/sim batch |
| Golden decision-log replay (needs Step 2's candidate-table log) | minutes | once per behaviour-preserving refactor |
| Pool gauntlet (2 legs × 60) | ~2.5 h | once per **binary** |
| Paired ladder run (400/side) | 2-4 days | once per **batch** — three total in this plan |

Batch fixes by file: all `calc.cpp` changes with their vectors, then all
`search_sim.cpp`, etc. One build/ctest per file group, one gauntlet per
binary. Commit granularity: one commit per file group with the finding
IDs in the message. No co-author trailers; `git commit -F`.

Binary naming continues the lineage: fix31 (correctness one-liners +
Phase 0), fix32 (state-bearing correctness), fix33 (post-cleanup
golden-identical rebuild), fix34+ (structural).

---

## Step 0 — Repo hygiene (½ day, no behaviour change)

Closes: Q1, Q20, Q19 (defaults), code-quality "mechanical facts".

- Commit the five audit docs (this one included).
- Untrack `decisions.jsonl` and `ml/imitation_rows*.jsonl` (move to an
  archive dir or LFS); add `decisions.jsonl` to `.gitignore`; delete the
  stale `stop.grind` in the repo root.
- Add `.gitattributes` (`* text=auto eol=lf`) and normalize the 8 CRLF
  files in one commit; add `.clang-format` (Google, 100 cols, regrouped
  includes) + `.editorconfig`; one formatting-only commit; strip trailing
  whitespace. CLAUDE.md's "keep each file's own line ending" rule is
  retired by this.
- `.gitignore` gaps (`CMakeUserPresets.json`, `compile_commands.json`,
  `.cache/`, `.venv/`); `-Werror` behind an opt-in CMake option;
  `--version` from the git hash via `configure_file` (replaces hand-copied
  SHA prefixes in the ledger).
- Tooling defaults: `session.py`/`audit.py` default paths relative to cwd
  and no account name baked in; `paired-launch.ps1`/`paired-watcher.ps1`
  make `-HomeDir/-ExeA/-ExeB/-OutName` mandatory.
- Schedule `scripts/update-data.ps1` (monthly) and add a data-age check at
  startup (M-generator "stale json"); switch the sets/levels/tera source
  to the in-tree `sets.json` while keeping pkmn's empirical item lists.

Gate: build + ctest green; `git status` clean; repo clone size sane.

## Step 1 — fix31: correctness one-liners (2-3 days)

No new state fields. Each item: unit check + mutation test. One gauntlet
for the binary.

**Calc (`calc.cpp` + `calc_test.cpp`)** — closes M1, M2, M3, M4, mechanics
MEDIUM calc items:
- `Snowscape` → `Snow` alias at ingestion (`battle_state.cpp:84`) and/or
  compare both everywhere (M1).
- Body Press: Def + Def stages, then the **user's Atk chain**, no Def-side
  modifiers (M2). Foul Play: target's raw Atk + target's stages, then the
  **user's** Atk chain (M3). Flip the three wrong pins at
  `calc_test.cpp:875-885`; add server-derived vectors from `simcheck.js`.
- `breaksMold` allow-list of `breakable` abilities (M4).
- `terashift` → `terashell` alias in `opponentCombatant`/calc; Ice Face as
  a Disguise-class first-physical-hit shield.
- Punk Rock offensive 1.3× on sound; Sacred Sword `ignoreDefensive`;
  Sunsteel/Moongeist/Photon Geyser `ignoreAbility`; Supreme Overlord from
  the opponent's faint count; Analytic via a `DamageContext::movesLast`
  flag (also fixes Payback/Avalanche); Protean/Libero first-move STAB at
  the calc level; Unburden ×2 Spe when `itemGone`; Jumpluff itemless set
  → Acrobatics 110; tera 60-BP floor exemption rule aligned to the sim;
  paralysis before the speed chain.
- `sim_fidelity.cpp`: set `itemGone`/`boosterActivated`/`disguiseBusted`
  like `opponentCombatant`; add the oracle-complete slice as the headline
  number.

**Simulator (`search_sim.cpp`)** — closes S3, S4, S11, S20, S22, M5, M6, M7,
mechanics sim one-liners, state LOW items:
- Recoil/drain/Knock-Off gating on `min(dmg, preHp)` (S3/M6).
- `if (fainted()) return` between residual damage and heals (S4).
- Self-boosts / Throat Spray gated on `(rng ? hit : evConnect > 0) &&
  !blocked` (S11/M7); Sheer Force suppresses folded self-boosts.
- MCTS terminal order: test `themDead` first, 0.5 on double KO (S20).
- Hazards target `foeSide`: add a `targetsSide` dex flag so they resolve
  into a fainted foe (S22).
- Flame Orb / Toxic Orb in `endOfTurn` (M5).
- Roar/Whirlwind: drop the Protect gate (they lack the `protect` flag).
- `cantusetwice` (Gigaton Hammer / Blood Moon) in `legalActionsFor`.
- Taunt/Encore = 4 when the target already moved this turn; Protect fails
  when the user acts last (no chain advance on Protect-into-switch).
- `procs()` honours accuracy in EV mode; forced-mode `blocked` still
  retypes Protean; para'd Protect user act-rolled once; Booster Energy not
  consumed under active sun/terrain; Wish after weather in residual order;
  Air Balloon pops on sub damage; Dauntless Shield/Intrepid Sword
  once-per-battle flag (seeded from the announced `|-ability|`); Truant
  parity on `turnsOnField`; Slow Start Spe halving + 5-turn expiry.
- Fire hits thaw the target / defrost moves thaw the user; HJK crash into
  an immune target certain; Rest fails under Electric/Misty terrain when
  grounded; Revival Blessing no longer heals the user (revive a fainted
  bench mon at 50%); Heat/Damp Rock 8 turns.

**Agent / request / manager** — closes S1, S12, S15, F1 (fallback part):
- `choiceLock` derived only from a **revealed** Choice item, never from the
  pessimistic guess; pessimism made world-local (S1).
- Scarf inference writes through `noteItem`; terrain guard; `predictSet`'s
  Choice lock gated on `mon.active`; outgoing mon's `lastMove` cleared (S12).
- `maybeTrapped` ≠ `trapped`: allow the switch, let `[Unavailable choice]`
  re-request; ignore for Ghost-types (S15).
- Fix the wrong comment at `battle_manager.cpp:314-318`; skip a
  re-delivered request whose rqid equals `pendingChoiceRqid` / honour
  `|sentchoice|` (state LOW).

Gate: ctest; mutation per item; `sim-fidelity` (expect oracle-complete
containment to rise from 0.865); gauntlet vs fix30 (regression gate only).

## Step 2 — Architecture Phase 0 (1-2 days, no behaviour change)

Closes: A Phase 0a/0b/0c/0e, Q3 (leaf lane), Q16 (readout struct), Q6.

- **Candidate-table logging**: per-action visits, `mixProb`, `avgScore`,
  per-world values, world seeds, and a **stage id** in `decisions.jsonl`
  (schema version field; `null` for the shortcut rows' `v`/`d`).
  Implemented as a `DecisionReadout` struct replacing the 8 `last*_`
  getters and the 12-positional-arg `logDecision` (Q16). This is the
  prerequisite for every golden replay and every offline metric later.
- **Parallel worlds**: run the K `runSearch` calls on a thread pool
  (thread-local rng/memo already make them independent). Keep 6 s at
  first; measure iterations/decision; decide later whether to bank it as
  time (more ladder games per session) or nodes.
- **Gate flags**: a `Gates` config struct with one bool per heuristic stage
  (gKO, priority finisher, finish rule, finish discipline, root switch
  veto, scored sack, anti-churn, tera rewrite, withdraw-block), defaults =
  current behaviour. Pre-register the off-experiments (gKO first).
- Root-only threat flags out of `SimMon` into a `RootContext` passed to
  `evaluate` (tests then run the production evaluator); centralize the
  scale-coupled constants (sigmoid 0.0125, ×400 inverse, census 80, band,
  tera 25/15, hidden 140) in one `EvalScale` struct; one `leafEval` entry
  point (delete the duplicate at `smart_agent.cpp:1472`).
- Remove the closed leaf lane from `bot_core` (`win_prob_net.h`,
  `leaf_eval.*`, `leaf_net.h`, `SimState::leafNet/rootHidden`, config
  `leaf_net`) to a branch, hash recorded in the ledger (Q2/Q3).
- Add a `seed` config key; make the agent's and the search's RNGs
  injectable (fixes the "retry up to 5×" tests and enables golden replay).
- Cache `predictSet` per decision; let MCTS reuse the solver's worlds;
  drop `lastRootSim_` in favour of a public `buildRootSim` (Q6).

Gate: ctest; golden replay of 1,000 logged positions under a fixed seed
gives identical root tables (parallel vs serial); gauntlet not needed
(no behaviour change) — ship inside the fix31 binary.

## Step 3 — fix32: state-bearing correctness (1-2 weeks)

Adds fields/rules. Each item unit-checked + mutation-tested. One gauntlet,
then **paired run #1: fix32 (A) vs fix30 (B)** with `conditionals.py`.

**BattleState tracks what the log exposes** — closes S16, S17, S18, F3
(lossy part), A Phase 0d, state LOW items:
- `startedTurn` on every side condition, weather, terrain, Trick Room,
  sleep, tox, Taunt, Encore, confusion, Yawn, Salt Cure — both sides;
  store the latest `Request` in the state (our PP reaches the sim); root
  fills `SimSide::*Turns`, `SimMon::sleepTurns/toxCounter/tauntTurns/
  yawnTurns/saltCure/mustRecharge`, Trick Room remaining (not 3).
- Our `typesOverride` from `typechange` start/end + `proteanUsed` (S16);
  our Taunt/Yawn/Salt Cure volatiles; our Transformed Ditto's stats from
  the copied species (S7); our `detailschange`.
- The bench copy of the active keeps the full move list (S17).
- `-invertboost/-swapboost/-copyboost`; their `|cant|` move-name reveals
  and `nopp` proof; `lastMove` cleared on `|cant|`; `typechange` without a
  types arg; Sleep Talk callee not stored as `lastMove`; Sticky Web Pressure
  exception.
- Log `|drag|` as a `called` record (resets streak and `turnsOnField`);
  count `|cant|` turns in the streak (S10). Re-measure the population
  pivot/setup rates under the `called` definition from decisions.jsonl.

**Opponent-evidence consistency** — closes S5, S6, S8, S9, S13, S14, F6:
- `predictSet`/`sampleRevealedSet`: relax constraints in order (item →
  ability → tera) before falling back; never fewer than the role-union
  moves (S5).
- Item pins gated on `lastItem.empty()`; clear `c.item` when `itemGone`;
  `boosterActivated` only for the current stay; item effects in calc/sim
  consult `itemGone` (S6).
- Transform guard on `-ability` and `harvestSourceTags` (S8).
- Zoroark world: family-key revealed check, any-role-compatible gate, keep
  the disguise species on the bench (S9).
- Boots pin checks grounding/Flying/Levitate/Balloon (S13); `[from]
  Magician|Pickpocket|Thief|Covet` never sets `originalItem` (S14).

**Simulator volatiles and reactive abilities** — closes S2/M8, S19, S21,
mechanics MEDIUM sim/ability items:
- `subHp` on `SimMon` (set 25, deplete, clamp, no overflow; no Knock Off /
  contact punish / Trick through it); both solvers' `hp + 25` → real sub HP.
- `healBlockTurns` (Psychic Noise), `lockedMoveTurns` (Outrage class, +
  fatigue confusion, switch veto), Throat Chop, partial trapping chip;
  Meteor Beam charge + Power Herb consumed once; Magic Bounce reflection
  (needs the `reflectable` flag) or at minimum a `uselessMove` veto.
- Imposter: snapshot pre-transform and restore in `leaveField` (S21);
  Baton Pass keeps the Sticky Web drop and passes the server's volatile
  set; `hpUncertainty` resets on a heal to full.
- Contact/on-hit status (Flame Body, Static, Toxic Chain, Poison Touch,
  Effect Spore) and on-hit boosts (Justified, Stamina, Weak Armor, Thermal
  Exchange, Water Compaction, Rattled, Anger Shell/Berserk) at the existing
  hit-reaction hook; absorb-ability payoffs (heal/boost); Soul-Heart,
  Battle Bond; Harvest; Embody Aspect; trapping abilities veto switch rows
  in `legalActionsFor` (known or sampled ability, Ghost exempt).
- Screens-breakers, Ice Spinner, Ceaseless Edge/Stone Axe `onAfterHit`;
  Encore same-turn override for a faster user; Rage Fist `timesAttacked`
  counter (tracked in `BattleState` + `SimMon`); Beat Up/Endeavor/Mirror
  Coat damage callbacks; Stomping Tantrum/Temper Flare/Lash Out/Fickle Beam.
- Sim `applyMove` enforces Choice/Encore locks itself (closes the MCTS
  `ChildKey` illegal-move case); MCTS child key gains a legality hash.

**Loader (`dex.cpp`)** — closes mechanics loader items:
- Read top-level `selfBoost.boosts` (Scale Shot), honour `self.chance`
  (Diamond Storm), keep sub-100% self-boost secondaries (Fiery Dance) as a
  chance field, `secondary.volatileStatus: confusion` + Dire Claw/Tri
  Attack, load `reflectable`/`cantusetwice`/`ignoreDefensive`/
  `ignoreAbility`/`selfSwitch`/`stallingMove`/`forceSwitch`/`charge`
  flags (the hand id-lists in `search.h` then read the flags), load
  `evs`/`ivs` per role into `RandbatsRole`; `isSetupMoveId` aligned to the
  generator's SETUP list (drop `meteorbeam`/`geomancy`/`amnesia`).
- `estimateRandbatsStats(base, level, role)` applies 0-Atk / 0-Spe from
  the role; HP step-down deliberately skipped (±1-2 HP).

**Generator model (`opponent_model.cpp`, `smart_agent_worlds.cpp`)** —
closes M9, generator MEDIUM items, A Phase 2b:
- Port `cullMovePool`'s pair table (SETUP×HAZARDS, SETUP×PIVOT,
  PHYSICAL_SETUP×PHYSICAL_SETUP, redundant attacks, MOVE_PAIRS, Rest⇔Sleep
  Talk) and the STAB / coverage / "Tera Blast user gets setup" enforcement
  into `drawRoleMoves`; verify against `gen_sample.json` (the 180k-set
  sample) that no impossible set is drawn and that per-role move
  frequencies match within noise.
- Family weights `min(ceil(formes/3),3)`; per-role empirical ability
  frequencies from `gen_sample.json`; the missing team constraints
  (double-weak ≤1, Freeze-Dry ≤4, Dry Skin/Fluffy, one L100, hazard/
  removal/screen exclusivity, Ogerpon/Terapagos as Tera Blast users,
  Illumise/Volbeat).
- **Weighted worlds**: average the per-world RM+ mixes by world likelihood
  (role prior × click evidence) — the first half of A Phase 2.

Gate: ctest; mutation per item; sim-fidelity; **sampler validation** (bot
sample vs generator sample: zero impossible sets, frequency match);
gauntlet; **paired run #1** vs fix30 with endgame + lead conditionals.
This is the batch with the largest correctness delta and the one that
must be measured on the ladder.

## Step 4 — Code-quality pass (1 week, behaviour-preserving)

Golden-pinned: the fix32 decision log replayed under a fixed seed must
produce identical root tables before and after each commit. Closes the
rest of the code-quality doc.

- **Dead code** (Q2-Q4, Q17, long tail): `contextPWin` forwarder,
  `Dex::item()/ability()` + the two JSON loads, write-only fields
  (`targetDropSum`, `OppActionRecord::turn`, `MoveOption::name`,
  `preSwitchExisted_`, `write(_, bool)`, `lastMixedPick()`), the 0.75 visit
  band and the maximin's private rng band, benchmark `getenv`s behind
  `#ifdef`, unused includes, `net::toUserId`.
- **Dedup** (Q5-Q13): one `SackCandidate` + `pickSackCandidate` (resolve
  the two divergences explicitly and test both); one endgame world loop;
  `actionKey`/`probToEval`; `SolverBase` + `rootRows`; `actChanceOf`,
  `residualChipPct`, `aliveCount`/`sideDefeated`, `hazardScore`;
  `moveFails(state, side, move)` used by both `uselessMove` and `applyMove`;
  shared `parseDetails`/`statusOf`/`split`/`contains`; `noteItemConsumed`;
  randbats ids normalized at load + cached family index; one damage/threat
  oracle over `search::` helpers (deletes the agent's mirrors — A P3);
  `DamageContext` factory; `outspeeds()` helper; threat-flag setter.
- **Reason strings → `enum class Stage`** (Q7) with `toString`; tests and
  the Python filters use the constants.
- **Splits** (Q14, Q15): `computeDamage` along its chain boundaries with
  named 4096 constants; `observe` along its helper seams; `Dex::load` per
  file; `main`'s login state machine into a class; `applyMove` behind a
  `Dice` policy object (EV/sampled/forced in one place — this also closes
  the remaining three-mode inconsistencies); `choose()` into stage objects
  over one context struct (A P5) — the last item, once the gate flags
  from Step 2 have told you which stages survive.
- **Modern C++ long tail**: `enum class Side`, `Action` factories,
  designated initializers, `std::optional` for the sentinels,
  `std::array<Turn,2>`, `[[nodiscard]]` on the value-returning API,
  `string_view` on the parsers, `static_assert` tripwires on
  `hashCombatant`/`hashSide`, `Config` namespaced + validated, `atoi` →
  `from_chars`, comment provenance moved to `docs/history.md`.
- **Tests/tools** (Q18, Q19): `makeSlot`/`makeRequest` into `fixtures.h`;
  `using` instead of suite-local forwarders; test registry in `check.h`
  (named cases, try/catch per case, argv filter); seeded MCTS tests
  instead of retry loops; timing checks → printf; unique temp filenames;
  direct tests for `protocol/message`, `util/config`, `login_retry`,
  `battle_manager` queue/tombstone; shared `tools/replay_common.h`; one
  HTTP fetcher; one `[battle] WON|LOST` parser; `hazard_score` emitted by
  C++ not recomputed in Python; `calibrate_winprob` `--out` defaults to
  scratch; mutation harness script over named guards.

Gate: golden replay identical per commit; ctest; one gauntlet on the
final binary (fix33) vs fix32 — must read even; no paired run needed.

## Step 5 — Docs restructure (1-2 days, alongside Step 4)

Closes: code-quality docs section.

- CLAUDE.md 458 → ~180 lines (build/test, architecture map incl.
  `calibrate_winprob.py`, 15-line pipeline summary, invariants, validation
  rules, closed lanes, operations, "current state" with the ONE open item).
- New `docs/history.md` (lineage + every RESOLVED ledger item + champion
  timeline as one dated table + measured baselines), `docs/known-gaps.md`
  (the single list of what sim/model/agent don't do — the LOW items left
  from Steps 1-3 go here), `docs/pipeline.md` (full stage text).
- Fix the stale claims (choose() length, Encore/confusion/|replace|/
  finisher marked fixed, `pickGuard`, "As of 2026-08-11", 8→9 suites, size
  bounds, ROADMAP/strategy annotations, `review-2026-08-11.md` STILL OPEN).
- Archive ROADMAP/strategy/round1-plan/review-2026-08-11 under
  `docs/archive/`; retire the `ml-pipeline-plan` memory to two index lines;
  cross-reference compute-saturation ↔ architecture review.

## Step 6 — Architecture Phase 1: POD state (1-2 weeks, behaviour-preserving)

Closes: A F1, F3 (representation part), A Phase 1.

- Dense integer ids for species/moves/items/abilities/types at `Dex` load;
  18×18 type-chart array; enums for status/weather/terrain;
  `Combatant`/`SimMon`/`SimState` fixed-size, trivially copyable
  (`moves[4]`, `types[2]`); strings only at the protocol boundary
  (`observe`, `Request::parse`, `/choose`, decision log); `hashSide`
  derived from one field list; damage memo keyed on ints, `hpPercent` out
  of the key except where HP matters.
- Measure iterations/decision before and after (expect 5-20×). Then decide
  with a pre-registered pool leg whether to spend it as depth/worlds or as
  a shorter clock.

Gate: golden replay identical (same seed → same root tables); ctest;
sim-fidelity unchanged; gauntlet vs fix33 even. Ship as fix34.

## Step 7 — Architecture Phases 2-3: the strength theses (each its own paired run)

Closes: A F5, F6, F7, F8, Phases 2-3, the remaining heuristic-layer items.

- **Heuristic-layer measurement**: with Step 2's gate flags, run the
  pre-registered off-experiments (gKO, finish rules, anti-churn) as pool
  legs; delete what measures null; route the gKO facts into the search as
  a pessimistic-item world / root prior (A P2).
- **Belief state**: one `OpponentBelief` per mon with weights over (role,
  item, ability) updated by reveals, click history, **damage observations**
  (calc bands vs observed delta), and turn-order speed bounds; absorbs the
  Scarf/Boots/pessimistic-item/Ditto inference from their four current
  owners; `sampleWorld` draws from the weights. Offline gate first:
  held-out log-likelihood of eventual reveals on the 5,000-replay corpus
  vs the uniform sampler, then decision-flip rate on logged tables.
- **Opponent replacement and pivot target as tree decisions** (forced-
  choice nodes in MCTS and both solvers).
- **Shared information-set tree**: one tree keyed by canonical action ids,
  each iteration draws a world, RM+ on the pooled joint table; optionally
  regret matching at interior nodes.
- **Paired runs #2 and #3**: belief state + weighted worlds; then the
  shared tree + replacement decisions.

## Step 8 — Architecture Phase 4: measurement infrastructure (parallel track)

Closes: A F9, Phase 4, tooling proposals.

- `tools/selfplay.cpp`: team generation from the randbats data,
  `playGame(agentA, agentB, seed)` over `simulateTurn` with sampled worlds
  in the loop; 1,000 games in minutes as a regression gate for search/eval
  changes.
- Turn-model fidelity: replay real logs through `simulateTurnForced` and
  diff state.
- SPRT stopping rule for pool and paired; bootstrap CI in
  `paired_difference`; calibrate a 2 s pool think-time; automate paired
  ops end-to-end (config gen, replay fetch, audit, ledger row).
- Learning lanes only after the candidate-table log exists: opponent-set
  posterior from the corpus; a third policy-prior attempt with a changed
  objective (search-disagreement weighting), gated by decision-flip.

Can start any time after Step 2; does not block the others.

---

## Coverage checklist

Architecture review: F1→6; F2→2; F3→3 (tracking) + 6 (representation);
F4→4; F5→2 (flags) + 7 (measure/route); F6→3 (consistency) + 7 (belief);
F7→7; F8→2; F9→8; Phase 0→2+3; Phase 1→6; Phase 2→3 (weighted worlds) + 7;
Phase 3→7; Phase 4→8; "what not to do" → stands.

Code quality: Q1→0; Q2,Q3→2; Q4-Q13→4; Q14,Q15→4; Q16→2; Q17→4; Q18→4;
Q19→0 (defaults) + 4; Q20→0; docs section→5; long tail→4.

State audit: S1→1; S2→3; S3,S4→1; S5,S6→3; S7→3; S8,S9,S10→3; S11→1;
S12→1; S13,S14→3; S15→1; S16,S17,S18→3; S19→1; S20→1; S21→3; S22→1; LOW
list→1 (sim/manager items) + 3 (state items) + 5 (`known-gaps.md` for the
by-design ones).

Mechanics audit: M1-M4→1; M5→1; M6,M7→1; M8→3; M9→3; MEDIUM calc→1; MEDIUM
loader→3; MEDIUM sim/move effects→1 (one-liners) + 3 (volatiles); MEDIUM
abilities/items→1 (calc-side) + 3 (sim-side); generator→3; LOW→5
(`known-gaps.md`); tool hygiene→1.

## Timeline (one person, honest)

| Step | Wall clock | Binaries / runs |
|---|---|---|
| 0 hygiene | ½ day | — |
| 1 fix31 one-liners | 2-3 days | gauntlet |
| 2 Phase 0 | 1-2 days | (inside fix31) |
| 3 fix32 state-bearing | 1-2 weeks | gauntlet + **paired #1** (runs 2-4 days in the background while Step 4 starts) |
| 4 quality pass | 1 week | gauntlet (fix33, must read even) |
| 5 docs | 1-2 days | — |
| 6 POD state | 1-2 weeks | gauntlet (fix34, must read even) |
| 7 Phases 2-3 | 3-6 weeks | **paired #2, #3** |
| 8 measurement infra | parallel | — |

Roughly: correctness measured on the ladder within ~3 weeks; the
structural rebuild validated within ~2-3 months. Every step leaves the
tree shippable; nothing waits on a later step except by choice.
