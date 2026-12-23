# The per-turn decision pipeline (`bot::SmartAgent::choose`)

The full stage text that CLAUDE.md summarises in fifteen lines. Every
claim here was checked against the tree at fix32 (git 67ff798); the
function is `SmartAgent::choose` in `src/bot/agent/smart_agent.cpp`
(1363 lines, lines 655-2017 at that commit). Order matters: earlier stages
preempt later ones, and every stage that decides writes its `Stage` id
(`src/bot/decision_readout.h`) and a prose `reason` into the
`DecisionReadout` that the decision log (schema 2), the tests and
`golden-replay` all consume. Every heuristic stage has a `gate_*` config
switch (docs/gates.md); the flag's default is the shipped behaviour — since
fix36 the guaranteed-KO shortcut (stage 2) and both finish rules (stage 4)
ship OFF (measured null / negative, docs/gates.md results ledger) and their
text below describes what `gate_*: true` re-enables.

## Stage ids

`Wait`, `TeamPreview`, `Bailout`, `Recharge`, `Opening`, `Forced`,
`GuaranteedKO`, `PriorityFinisher`, `SackHold`, `SackRevenge`, `Sack`,
`SwitchPick`, `Endgame1v1`, `EndgameChanceFree`, `Mcts`, `MctsMix`,
`Maximin`, `Fallback` (`enum class Stage`, decision_readout.h). The JSON
`stage` field is `toString(Stage)`; tools filter on it (`mcts`, `mctsMix`,
`endgame1v1`, `endgameChanceFree`, `gko` …), humans read `reason`.

## 1. Forced situations

`wait` requests, team preview (`default`), a recharge turn (Hyper Beam
class), the opening branch when the opponent is still unknown (strongest
STAB by BP × accuracy — rare: only when the request precedes the lead
reveal), forced switches (which run the switch stages 4a-4d below), and a
trapped mon with a single usable move (`Forced`, "forced: only move").
A request the sim cannot act on at all is `Bailout` ("default").

## 2. Guaranteed-KO shortcut (`gate_gko`)

**Gated off by default since fix36; measured null / negative — see
docs/gates.md** (gKO-off leg 30-30, the combined gKO + finish-rules-off leg
34-26 with every endgame conditional leaning the off arm). The shipped bot
sends these positions through the search, where the KO move is an ordinary
root row; the log's `gko` stage id only appears under `gate_gko: true`.
What follows is the stage as it behaves when re-enabled.

Fires only when the KO is provable: the worst case over their possible
abilities AND items (Focus Sash included as a defensive candidate) still
KOs. Vetoed by: a Substitute, our sleep/freeze (`mayNotAct`), a Ditto
target, a revealed EQ-immune bench mon with no answer move, their unspent
tera able to blank it (Magnezone may roll tera Flying), Triage / union
recovery healing through it, and a 15% damage headroom requirement when we
are slower (`threat.maxPercent < ourHp - 15`) — being wrong while slower is
a free death. The comparator ranks `!teraBlanked` above `teraSafe`. A gKO
never proposes tera. Historically ~11% of its firings were wrong (audit),
which is why `gate_gko: false` is the first pre-registered off-experiment.

## 3. Priority finisher (`gate_priority_finisher`)

Slower, about to be KO'd (`theyCanKOUs`), and a priority move guarantees
the KO. Sucker Punch is excluded (it fails into a status click — the search
prices that). Same sleep/freeze, Ditto and Substitute exclusions as stage 2,
and our effective priority (`effectivePriority`: Grassy Glide, Gale Wings,
Prankster, Triage counted) must beat their best lethal priority
(`theirLethalPriority`). It applies none of stage 2's accuracy / tera
guards — a deliberate last-gasp gamble, documented as open in
docs/known-gaps.md.

## 4. Switch stages (forced switches and the root switch block)

- **4a. Root switch veto** (`gate_root_switch_veto`): a bench row whose
  arrival dies before it can move is vetoed in the root sim; the
  survival-margin hold keeps it when the margin is positive; `doomedIdx`
  feeds the sack accounting of a search-chosen switch.
- **4b. Scored sack** (`gate_scored_sack`): when every candidate is
  doomed, the scored-sack branch picks the cheapest stake; a 2-sack-per-mon
  cap counts both `pickSwitch` sacks and search-chosen switches into doomed
  mons (`sacksAgainst_`). Sucker Punch never earns the priority revenge
  tier (`SackRevenge`).
- **4c. Hold vs an unbreakable wall** (`SackHold`): the observed-wall
  trigger needs 3 RESOLVED attacks.
- **4d. Forced-switch ranking** (`SwitchPick`, `smart_agent_switch.cpp
  pickSwitch`): matchup score with entry-hazard cost from the sim's
  tera-aware rules; trapped vetoes every switch row in the root sim.
- **Finish rule** (`gate_finish_rule`, pre-search move filter): opponent
  under 15% with a covering finisher strips zero-damage rows from the root
  move list. **Finish discipline** (`gate_finish_discipline`): opponent
  under 15%, safe, and not out-healing us vetoes every switch row
  (`oppOutHealedUs` is same-mon gated). **Both gated off by default since
  fix36; measured null / negative — see docs/gates.md** (finish rules off
  27-33 with the opp <= 15% conditional 62% vs 58%; combined leg 34-26):
  the shipped search sees every move and switch row in these positions.
  Neither rule writes a `reason` label — their footprint in a log is the
  stripped rows and the `vetoedSwitches` list, which is how the fix35 vs
  fix36 golden diff attributes them.

## 5. Stochastic endgame solver (`Endgame1v1`, `search::endgameSolve1v1`)

Runs when at most 3 living mons remain in total (1v1, 2v1, 1v2) and
nothing is hidden (`hiddenCount == 0`). Chance is *enumerated*: act
chance, accuracy, speed ties, KO-straddling damage rolls (pKo floored at
1/16) and Protect success (certain when fresh, 1/3^n consecutive,
conditioned on the protector acting) become probability branches over real
states via `simulateTurnForced`. Values are honest win probabilities, so it
preempts **even on losing sheets** — the maximin row is the best available
gamble. Switches are deterministic clicks; a faint's replacement is forced
with one bench mon; a simultaneous last-mon double KO is 0.5. Depth cap 24
(`endgame.h`). It solves `min(sample_worlds, 4)` sampled worlds in
parallel (`search_threads`) with `max(150, search_time_ms / 3 / worlds)` ms
each (0 ms = iteration-capped under `search_iterations`); the worlds are
shared with stage 7 when the solve declines. Measured: ~13% of games end
1v1; the solver lifted conversion 33% vs 17% (paired v3) and 2v1-ahead
66.7% vs 58.7% (paired v4).

`gate_solver_hidden` (round 2, default off — docs/gates.md): the same
solver also runs with an UNREVEALED opponent slot when the position is
endgame-small once the hidden slot is counted (ours ≤ 2, theirs revealed +
hidden ≤ 2, e.g. 2v2 with one hidden). Each sampled world already
materializes the hidden slot as a concrete phantom set, so the world loop is
unchanged (same budget rule, `Endgame1v1` stage, sheet averaging); depth 24
when the counted total is ≤ 3, **4** for a 2v2 (measured: a 2v2 stochastic
tree does not converge — depth 4 ~50 ms/world, depth 6 3-6 s, depth 8 blows
4M nodes — so the KO race is enumerated exactly for 4 turns and the sigmoid
leaf prices what is left); the phantom carries only what the world drew (full HP, the sampled item, no
pessimistic guess or lock), so no KO / item claim about it is ever a
"revealed" fact. Motivation: game 2672032604 t22 (paired run #1), a 2v2
with one hidden that fell to MCTS in its saturated regime. Stage 6 is not
extended: its exact 0/1 claims must not rest on a sampled phantom.

## 6. Chance-free ≤2v2 solver (`EndgameChanceFree`, `search::endgameSolve`)

Both sides ≤2 living, nothing hidden. Exact 0/1 only on provably diceless
lines; a heuristic sigmoid leaf otherwise (depth cap 14). Since the 2026-08-26
audit it honours the roll slack of EARLIER smeared hits
(`SimMon::hpUncertainty`, reset on a heal to full): a KO is exact only when
the low roll clears the high end of that band. It refuses every new chance
source Step 3 added (contact/on-hit status abilities, Fickle Beam, Dire
Claw / Tri Attack secondaries). It may preempt only with a world-averaged
sheet ≥ 0.5 — its sub-0.5 sheets are usually EV artifacts.

## 7. MCTS (`Mcts` / `MctsMix`, `search::mcts`)

- **Worlds**: K = `sample_worlds` (16) concrete opponent worlds from
  `sampleWorld` (smart_agent_worlds.cpp), world 0 carrying their possible
  tera, world 1 the Zoroark world when a Zoroark set fits the active's
  reveals. Every world is sampled with the agent's rng, then every
  world's search seed is drawn, THEN the searches run — on a thread pool
  when `search_threads` > 1 (0 = logical CPUs), each with its per-world
  budget `max(200, search_time_ms / K)` ms (or exactly `search_iterations`
  iterations), aggregated in world order so the root table is
  bit-identical to a serial run under the same `seed`. Shipped default is
  serial (8 threads measured ~58% of the serial iteration count on this
  8-CPU box; banking the wall clock as time or nodes is a pre-registered
  experiment).
- **Tree**: MCTS-DUCT over one world, depth cap 12, open-loop (every visit
  re-simulates the turn with sampled chance). Children are keyed by joint
  action AND resulting actives AND a legality fingerprint
  (`mcts::legalityKey`: locks, Encore, recharge …) so a node's frozen action
  list is never reused under a different lock state. Our side UCB1; their
  side PUCT (c = 1.25) with the imitation prior (`policy_prior`, 47-feature
  MLP) scaled by the live `OpponentProfile` and the stay-streak multiplier.
  Leaves: `sigmoid(EvalScale::kLeafSigmoid = 0.0125 × (evaluate(s) −
  rootEval))`; terminal tests their side first (double KO = 0.5).
- **Root**: aggregates **policies, never values**, across worlds. Each
  world's joint child table is a payoff matrix solved by regret matching
  (RM+) into an equilibrium mix (fix28); the mixes are averaged with the
  worlds' likelihood weights (`RootContext::worldWeight`, normalised to
  mean 1 — Step 3B; role prior × click evidence) and sampled with a
  `kMixFloor = 0.10` floor. When their active's sweep census exceeds
  `kFragileCensus = 80` the mix collapses to the top-weight row (variance in
  a fragile position donates a turn to a sweeper). A pick that is not the
  visit-best row is `MctsMix` ("search mix"; expected 5-15% of search
  decisions, 16.0% on the fix31 pool leg). `Maximin` is the "smart" agent
  and the degraded fallback when no world produced a table.
- **Candidate table** (schema 2): per row `key` (`m<move>` / `m<move>T` /
  `s<slot>`), `visits`, world-summed `mixProb`, visit-weighted `avgScore`,
  and per world `{visits, avgScore, mixProb, worldWeight}`; plus
  `worldSeeds`, `worldIterations`, `worldWeights`, `vetoedSwitches`,
  `chosen`. `v` = root value, `d = v − rootEval`; both null on shortcut
  rows.

## 8. Emission discipline

- **Anti-churn** (`gate_anti_churn`): a repeat switch (`turnsSinceSwitch_
  ≤ 1`) is played only when the calibrated P(win) edge over the best move
  row exceeds 0.04 (`contextPWinLogistic`), or staying is lethal, or a
  no-progress loop was detected.
- **Withdraw block** (`gate_withdraw_block`): never voluntarily withdraw
  the only mon whose best attack covers ≥ 90% of a live enemy win-condition
  unless staying is lethal.
- **Tera rewrite** (`gate_tera_rewrite`): the search decides tera, then
  `teraDiscipline` (smart_agent_threat.cpp) rules on the spend: alreadyKO >
  sweep denial (may FORCE tera onto an un-tera'd row) > the calibrated
  P(win) gate (blocked below 0.10 or with nothing revealed) > status >
  convertsKO / flipsDefense / breaks2HKO > noBenefit; the deciding clause
  is logged.
- `Fallback`: emission fell back to the best expected-damage move.
- Every decision logs `pwin` (`win_prob`: logistic calibration of `v`,
  AUC 0.77), `mixedPick`, the tera clause and the candidate table.

## The internal game model (`search::SimState` / `simulateTurn`)

- **Plain data (Step 6, architecture Phase 1).** `SimState` is trivially
  copyable (a `static_assert` in search.h): species / moves / items /
  abilities are interned 32-bit symbols (`data::SpeciesId` / `MoveId` /
  `ItemId` / `AbilityId`, `src/data/ids.h`; `sym == "magicguard"` is one
  integer compare, `sym.str()` a lock-free table probe), types / status /
  weather / terrain are enums (`TypeList` holds two), the move lists are
  inline (`MoveList`, 24 slots — the ROOT carries their possible-move
  union, 20 for Mew, until `sampleWorld` draws a set; `MoveList4` for our
  real sets), `SimSide::mons` is a 6-slot inline vector, the type chart is
  a `[21][21]` array. Strings exist only at the protocol boundary
  (`BattleState`, `Request`, the root builders, `/choose`, the logs and
  readout). The damage memo keys integer words under a multiply-xorshift
  mixer and reads `hpPercent` only where the calc does (exact for the five
  HP-scaled moves, threshold buckets otherwise). Measured on this box:
  ~3.5x the MCTS iterations per 6 s decision of fix33 (serial, same
  seed; golden-replay `--bench 1`), every step golden-identical.
- `simulateTurn(s, ours, theirs, dex, rng)`: `rng == nullptr` = **EV mode**
  (deterministic; chance smeared into expected values or gated at ≥ 0.5 —
  what maximin and the threat helpers use). Non-null = **sampled mode**
  (accuracy, rolls, full-turn status loss, confusion, Protect, secondaries,
  Harvest, Shed Skin actually roll — what MCTS playouts and `selfplay`
  use). `simulateTurnForced` = **forced mode**, both clicks' dice
  pre-decided (`ForcedClick`), used by the stochastic solver and
  `turn-fidelity`. All three run ONE `runTurn()` (audit 2026-08-26): EV
  mode keeps a deterministic us-first speed tie, sampled mode flips a coin,
  forced mode branches it.
- **EV mode lies about coin flips** by construction. Anything that claims
  exact 0/1 values must either prove the line diceless (chance-free gate)
  or enumerate the dice (stochastic solver). This is the fix10/fix12
  lesson; treat any new exact-value pathway with the same suspicion.
- **Turn-counted state** (0 = unknown / never expires, which the root
  imports for durations the protocol does not expose — since Step 3A the
  protocol-visible ones are counted in `BattleState` (`MonTimers`,
  `SleepTimer`, side/field remaining turns) and imported): counted sleep
  (Rest = 2 failing turns; an inflicted sleep 1-3 sampled / 2 EV; a
  root-observed sleep without a counter keeps the 0.45 act chance and wakes
  on acting), the Protect stall counter, Choice locks, Encore / Taunt /
  confusion / Yawn timers, Tailwind 4, screens 5/8, weather / terrain 5
  (Heat/Damp Rock 8), Trick Room 5, turns on the field (Fake Out / Speed
  Boost / Truant parity / Slow Start), tox counter, Salt Cure, recharge.
- **Step 3 volatiles** (all on the `encoreTurns` template, cleared by
  `leaveField`): Substitute with its own HP pool (`subHpLeft`, 25 fresh,
  hits capped at what is left, no Knock Off / contact punish / Trick
  through it), Heal Block 2 (blocks EVERY heal, server `onTryHeal`), Throat
  Chop 2, Outrage-class lock + fatigue confusion, partial trapping (5-6
  turns, 1/8 or 1/6 chip, Ghost / Shed Shell exempt), two-turn charge moves
  (Meteor Beam + Power Herb consumed once), Rage Fist `timesAttacked`,
  `fullMoves` (the active's complete move list survives a switch-out so
  "switch to reset the lock" is valued). The sim enforces Choice / Encore /
  rampage / charge locks itself (`search_internal.h lockedClick`).
- **Reactive abilities and callbacks**: contact/on-hit status (Flame Body,
  Static, Toxic Chain, Poison Touch, Effect Spore) and on-hit boosts
  (Justified, Stamina, Weak Armor, Thermal Exchange, Water Compaction,
  Rattled, Anger Shell / Berserk), absorb-ability payoffs, Soul-Heart,
  Battle Bond, Harvest, Embody Aspect, Magic Bounce reflection, trapping
  abilities vetoing switch rows in `legalActionsFor`; screen-breakers, Ice
  Spinner, Ceaseless Edge / Stone Axe, Encore's same-turn override, Beat Up
  / Endeavor / Counter / Mirror Coat, Stomping Tantrum / Temper Flare /
  Lash Out / Fickle Beam; Flame / Toxic Orb, Dauntless Shield / Intrepid
  Sword once per battle.
- **Items react** (`Combatant::heldItem()` is empty once `itemGone`, so a
  knocked-off item never keeps acting): Knock Off removal, Trick, Sitrus /
  Lum / Chesto, Focus Sash, Air Balloon, Weakness Policy, White Herb,
  Throat Spray, Booster Energy (not consumed under active sun/terrain).
  Pivots bring in the greedy replacement (`bestReplacement`); post-faint
  replacement is likewise greedy inside the tree — unless
  `gate_tree_replacement` is on (Step 7, docs/gates.md): then
  `SimState::deferReplacement` leaves the fainted active in place and the
  tree (MCTS forced-choice nodes, the solvers' max/min enumeration) picks
  the replacement and the pivot target (`Action::pivotTo`). Damage
  is floored to whole percent.
- Still NOT modeled: the delayed landing of Future Sight / Doom Desire
  (the re-click lock is), Perish Song, Destiny Bond, semi-invulnerable
  turns, random crits, Sleep Clause, and the long tail in
  docs/known-gaps.md.

## Opponent modeling

- `battle_state` accumulates everything revealed (species, moves +
  **per-move click counts** for PP incl. Pressure's 2x drain, items incl.
  `lastItem` after knock-off/consumption and `originalItem` for evidence,
  ability, tera, boosts, hazards, timers, `timesAttacked`). `[from]
  ability:` sourced move lines (Magic Bounce / Dancer) touch nothing;
  move-sourced `[from]` lines (Sleep Talk callee, locked continuation),
  `|drag|` arrivals and `|cant|` turns are `called` records — revealed but
  not decisions (`OppActionRecord::called`). Struggle is never a revealed
  move. `|replace|` (Illusion) migrates the disguise's evidence to the real
  species without resetting boosts (`handleReplace`). A transformed
  (Imposter) mon's announced ability is not filed as its own.
- `predictSet` (opponent_model.cpp) filters randbats roles by everything
  revealed — item evidence is the ORIGINAL item (a Tricked-in or stolen
  item says nothing about the set; `[from] Magician|Pickpocket|Thief|Covet`
  never sets it); `role.items` IS complete (verified 101/102 — do not
  re-port the generator's item rules). Contradictory evidence relaxes
  constraints in order (item → ability → tera, `compatibleRoles`) instead of
  collapsing to the revealed moves (S5); never fewer than the role-union
  moves. PP-exhausted moves are filtered at this source. Item pins are
  gated on `lastItem.empty()`; the Boots pin checks grounding.
- `sampleRevealedSet` (moves + ability + item from ONE role) and
  `sampleHiddenTeam` (species prior per FAMILY with the generator's
  `min(ceil(formes/3), 3)` weights, then forme; randomTeam's constraints:
  ≤2 per type, ≤3 weak / ≤1 double-weak per attacking type, one L100, one
  SR / Web setter, Illumise/Volbeat, Ogerpon/Terapagos as Tera Blast
  users) build concrete worlds. `drawRoleMoves` is a port of the
  generator's own moveset builder (`gen::Builder`: `cullMovePool` pair
  table, STAB / coverage / setup enforcement, MOVE_PAIRS), validated
  against 180,000 generated sets (docs/internal/sampler-validation-2026-08-26.md).
  Abilities draw from the empirical per-role table
  `data/gen9_role_abilities.json`. A transformed mon keeps the root's
  copied moveset; a knocked-off item is never re-issued; the root's
  pessimistic item guess (`itemPessimistic`) is world-local and never
  choice-locks a world (S1). Each world carries a likelihood weight
  (`RootContext::worldWeight`) that the root mix average uses.
- ONE definition of "setup move": `search::isSetupMoveId` (the generator's
  SETUP list, aligned in Step 3 — Meteor Beam / Geomancy / Amnesia are not
  setup). The dex folds guaranteed self-boost secondaries into
  `selfBoostSum`, so `selfBoostSum > 0` is NOT "setup".
- Live profile (`OpponentProfile`): pivot / setup / status / threat-pivot
  rates from this opponent's real decisions, Bayesian-shrunk to population
  rates (`kPopPivotRate` 0.152, `kPopSetupRate` 0.07, `kPopStatusRate`
  0.18, `kPopThreatPivotRate` 0.192 — re-measured 2026-08-27, unchanged:
  docs/internal/profile-rates-2026-08-26.md). **Stay-streak conditioning**: P(they
  switch) is scaled by how many turns their active has already stayed
  (`kStayStreakMult`, measured table with a 7x range — fix15, the single
  biggest validated gain: +73 Elo vs fix12 at p=0.005 across ~1250 games).
  The profile reaches the search only through PUCT's prior (architecture
  review F6) — a Phase 2 item.
