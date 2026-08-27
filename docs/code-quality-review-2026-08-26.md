# Code-quality review — 2026-08-26

Companion to `architecture-review-2026-08-26.md` (which covers structure;
nothing there is repeated). Five parallel readers (battle/data/net,
search/eval, agent, tests/tools/build, docs) plus mechanical checks. Every
"dead" claim was grepped across src/, tests/, tools/. Nothing was changed.
Line numbers are from `af56056` and will rot — the function names won't.

## Mechanical facts

- No `.clang-format`, `.editorconfig`, `.clang-tidy`, `.gitattributes`;
  no cppcheck/clang-tidy/clang-format installed. Style is per-file mood
  (calc.cpp: 109 brace-less single-line ifs vs 51 braced).
- Functions > 150 lines: `SmartAgent::choose` **1508** (CLAUDE.md says
  ~1200, audit doc ~1400), `applyMove` 641, `computeDamage` 515,
  `BattleState::observe` 474, `Dex::load` 248, `evaluate` 235,
  `uselessMove` 193, `main` 192, `runTurn` 172, plus three tool mains.
- 8 CRLF files (CLAUDE.md lists 4): CMakeLists.txt, decisions.jsonl,
  ml/calibration.json, battle_state.cpp, calc.cpp, opponent_model.cpp,
  leaf_net.h, win_prob_net.h. `core.autocrlf=false`.
- **~500 MB of regenerable JSONL is tracked**: decisions.jsonl 94 MB
  (18 commits — and it is also the live output path of a bot run from the
  root), imitation_rows{,_v3,_v4}.jsonl 82/94/233 MB. `.git` is 455 MB.
- 217 `const std::string&` params vs 8 `string_view`; zero
  `[[nodiscard]]` in search/eval; 1 TODO in all of src/.
- Comment density 35-63% in most headers, much of it session/fix
  provenance ("S25 seq230", "a 9-HP Moltres", "was 200k").
- `stop.grind` is present in the repo root (ignored): a bot started from
  the root exits immediately.

## Top 20 cleanups, ranked by value / effort

1. **Untrack the JSONL** (decisions.jsonl + ml/imitation_rows*). LFS or an
   archive dir; `.gitignore` decisions.jsonl. Highest value/effort here.
2. **Delete `win_prob_net.h`** — only caller is one parity test; generator
   `vh_export.py` does not exist. Same class: `leaf_net.h` /
   `leaf_eval.*` / `SimState::leafNet` / `SimState::rootHidden` / config
   `leaf_net` carry a lane closed 4x through every SimState copy and every
   MCTS leaf branch. Move to a branch or tools/, keep the commit hash in
   the ledger.
3. **Delete the dead Dex item/ability layer**: `Dex::item()/ability()`,
   `ItemData`/`AbilityData`, the two maps and the loads of items.json /
   abilities.json have zero callers except a count line in main.cpp.
   Also write-only: `MoveData::targetDropSum`, `OppActionRecord::turn`,
   `MoveOption::name`, `BattleState::preSwitchExisted_` (≡
   `preSwitchSnapshot_.has_value()`), `DecisionLog::write(_, bool flush)`
   (both callers pass true), `SmartAgent::seed()` (never called — no
   decision in the repo is reproducible), `lastMixedPick()` getter.
4. **`contextPWin` → delete the forwarder**, rename `contextPWinLogistic`.
   Its 12-line comment describes a reverted net.
5. **One `SackCandidate` + `pickSackCandidate()`** for the two sack-logic
   copies (smart_agent_switch.cpp `pickSwitch` vs the root-veto branch in
   `choose`). They diverge in two places nobody documented as intended:
   `survivesToMove` (`outspeeds || margin > 0` vs `outspeeds`) and the
   second "every candidate revenges" pass lacks the `!sackedBefore` guard
   in the root copy. That is a behaviour difference hiding in duplication.
6. **One endgame world loop**: the stochastic and chance-free blocks in
   `choose` are the same 45 lines parameterized by (solver, depth, budget
   divisor, preempt predicate). With it: one `actionKey(Action)` (3
   copies) and one `probToEval(rootEval, p)` (the `(p-0.5)*400` inverse of
   the MCTS sigmoid is spelled by hand 6x in the agent, `*200`/`±600` in
   leaf_eval).
7. **Reason strings → `enum class Stage`**. `lastDecision_` is set at 22
   sites with prose and consumed as control flow: 35 `lastDecision()`
   assertions in agent_test (24 exact string compares), 8
   `lastTeraClause()` string oracles, `tools/audit` and `distill_leaf.py`
   grep "search mix"/"endgame solve", and the agent itself parses
   `" switch v="`. Keep the string as derived output; log the stage id.
8. **Merge the Solver scaffolding**: `Solver` and `Solver1v1` share
   byte-identical budget/deadline/clock/leaf members and root loops
   (endgame.cpp); a `SolverBase` + `rootRows(valueFn)` removes ~80 lines.
9. **One act-chance function**: the `earlybird ? 0.65 : 0.45 / frz 0.20 /
   par 0.75` table is written 4x (applyMove, runTurn Protect gate,
   clickBranches, and its complement for Sleep Talk). One residual-chip
   function: brn/psn/tox/leech numbers live in endOfTurn and are
   re-derived in `uselessMove` and `evaluate` with a different tox
   expression. Five alive-count implementations → `aliveCount(side,
   includeHidden)` + `sideDefeated(side)`; the terminal test
   `!sideAlive && hiddenCount == 0` is written 4x.
10. **`uselessMove` re-derives applyMove's fail rules** (Rest at full,
    Belly Drum HP bars, once-per-stay, powder/Good-as-Gold/Prankster-into-
    Dark, Yawn/Taunt re-application, Sub ≤25, Leech Seed vs Grass, screens
    up; Fake Out's rule is in three places). A `moveFails(state, side,
    move)` used by both makes the sim the single authority; uselessMove
    keeps only heuristic vetoes.
11. **Shared parsers**: four `", L"` + `atoi` level parsers, three
    `speciesFromDetails` (+ a fourth in replay_extract.cpp), two identical
    `statusFromCondition`/`statusToken`, three hand-rolled `split`s
    (`|`, `\n`, `/`), four `contains`/`hasType` definitions, three
    "consumed item" mutation blocks in battle_state.cpp, three
    Trick-tag tests, five `pendingChoice` reset triplets, `net::toUserId`
    ≡ `util::toId`.
12. **Normalize randbats ids at load**: `RandbatsRole::items/abilities`
    are display names, so `predictSet` (called ~hundreds of times per
    decision via the threat helpers) `toId`s every item/ability of every
    role on every call; `sampleHiddenTeam` rebuilds the family index from
    all ~500 entries per world per decision. Cache both in `Dex`. Pass
    `const PredictedSet&` into the threat helpers instead of recomputing.
13. **Load `selfSwitch` / `stallingMove` / `forceSwitch` from moves.json**
    and make `isPivotMove`/`isProtectMove`/`isPhazeMove` read the flag;
    the hand lists differ from the JSON (`endure`, `matblock`,
    `revivalblessing`) in ways nobody decided.
14. **Name the 4096-unit constants in `computeDamage`** (`6144` ×22,
    `2048` ×12, `8192` ×8, `5325` ×7 …) and split it along the chain
    boundaries its own comment names (base power / atk / def / final).
    Split `observe` along its existing helper seams; `Dex::load` into
    per-file loaders; `main`'s login-retry state machine into a class.
15. **`Dice` object for applyMove's three modes**: seven separate
    `forced ? … : rng ? … : EV` ternaries encode "branch / roll / smear-
    or-gate-at-0.5" slightly differently (`procs` gates on
    `p*grace*act >= 0.5`, the phaze gate on `act >= 0.5` alone). Found
    while reading: in EV mode a third consecutive Protect both "fails" at
    89% and increments `protectCount`, so the next reads 1/27.
16. **`DecisionReadout` struct** replacing 8 `last*_` getters copied by
    hand in battle_manager and the 12-positional-arg `logDecision`; add a
    schema version and `null` for the shortcut rows whose `v`/`d` are
    logged as an ambiguous 0. `slotHpPercent` exists twice with different
    return types and semantics (decision_log.cpp vs smart_agent_internal.h).
17. **Retire the 0.75 visit band** in `choose` (only the empty-mix
    fallback uses the threshold; the census-collapse and empty-band
    guards are equivalent to max-over-agg / `agg.empty()`), and the
    maximin's own ±8 band with its private `thread_local` rng — the
    maximin is production-reachable only as a degraded fallback, which
    should be deterministic. Fix the `search.h` comment that still calls
    the 0.75 band the mechanism.
18. **Test infrastructure**: `makeSlot` (116 uses) and a `makeRequest`
    builder into fixtures.h; replace the four suite-local `makeMon`
    forwarders with `using`; battle_state_test hand-rolls `makeState` 5x;
    a 20-line test registry in check.h so a crash in section 12 of a
    2400-line `main` doesn't hide sections 13-57; seed the agent rng in
    the five MCTS tests instead of "retry up to 5x"; move the three
    wall-clock `CHECK(ms < N)`s to printf; fixed temp filename in the
    decision-log test races concurrent ctest runs.
19. **Tooling hygiene**: `session.py` hard-codes the absolute repo path
    and the account name as defaults; `paired-launch.ps1`/`watcher`
    default to a dead scratchpad path and old binaries (make the params
    mandatory); two 429-retry fetchers (scrape.py vs session.py);
    duplicated replay loader + `|player|` resolution + dir walk between
    replay_extract and sim_fidelity (the latter doesn't sort, swallows
    every exception without naming the file); three parsers of the
    `[battle] WON|LOST` log grammar; `hazard_score` in Python vs
    `hazardScore` in C++ feeding the same calibration; `calibrate_winprob`
    defaults `--out` onto a tracked file; pandas imported by one script.
20. **Formatting + line endings in one commit**: `.clang-format`
    (Google, 100 cols, regrouped includes), `.editorconfig`,
    `.gitattributes` `* text=auto eol=lf` + normalization (the CLAUDE.md
    "keep each file's own ending" ritual goes away), trailing-whitespace
    strip (60+ files), `-Werror` behind an opt-in CMake option so
    "warning-free" is enforced, `--version` from the git hash via
    `configure_file` instead of hand-recorded SHA prefixes.

## Long tail by area

### Modern C++ / style

- Bool-parameter traps: `SmartAgent(dex, int, bool, int, int, bool)`,
  `teraDiscipline(.., bool, bool, bool, bool)`, `pivotOut(st, ours,
  id=="batonpass", id=="batonpass"||id=="shedtail", dex)`,
  `legalActionsFor(side, true, dex)` / `filterUselessMoves(.., true/false,
  ..)` at 8 sites, `ShowdownClient(url, bool insecureTls)`,
  `applySideCondition(.., bool start)`, `effectiveSpeed(.., bool
  tailwind, ..)`. An `enum class Side { Us, Them }` with
  `SimState::side(Side)` removes the `ours ? st.us : st.them` idiom (10+
  sites).
- Sentinels where `std::optional` fits: `lastPWin_ = -1`,
  `lastThreatTypical_ = -1`, `theirLethalPriority = -100`,
  `SearchResult::{hasBestMove, bestMove, bestMoveValue}`,
  `ObservedPokemon::transformedInto/Level`, `ActiveBattle::pendingChoice
  + pendingChoiceRqid`, nullable `const MoveEval*` picks.
- Positional aggregates: `{Action::Move, "", 0, false}` at 12 sites →
  `Action::noop()/move()/switchTo()`; `cands.push_back({i, score, doomed,
  … 10 fields})` → designated initializers; `DamageContext` built by hand
  at 13 search + 6 agent sites → a factory; `ChildKey` 4-tuple with
  `std::get<0>` at the use site → named struct.
- `runTurn` heap-allocates a `std::vector<Turn>` of two elements per
  simulated turn; `std::array<Turn,2>`. `movePriorityOf`/`actionPriority`
  return `double` for integer priorities and compare with `==`.
- Two boost-multiplier implementations (`boostedStat` exact integer vs
  `boostMultiplier` double) used interchangeably; implicit double→int
  narrowing at `search_sim.cpp` Intimidate/def sites.
- `Fnv1a` is boost::hash_combine, not FNV-1a; `hashCombatant` and
  `hashSide` must be hand-synced with their structs (a `static_assert`
  on `sizeof` is the cheap tripwire).
- Five separate atk/def/spa/spd/spe five-field groups (`Boosts`,
  `selfBoost*` ×2 in `MoveData`, `paradoxBoostedStat`'s parallel arrays,
  `applyBoost`/`setBoost`'s selector) want `std::array<int,5>` + a stat
  enum.
- `Config` is in the global namespace with snake_case members;
  `using battle::calc::Combatant; using search::contains;` at namespace
  scope in `smart_agent_internal.h` leaks into every includer;
  `search.h` pulls all of `battle_state.h` for two structs;
  `policy_prior.cpp` includes `util/ids.h` unused; `mcts.cpp` runs two
  `getenv`s per world per decision for profiling output.
- Three independent RNGs (`search.cpp` thread_local, `mcts.cpp`
  thread_local, `SmartAgent::rng_`) none injectable → no reproducible
  decision, hence the retry-loop tests.
- `smartAgents_` is `std::map`, `battles_` `unordered_map`; `wins_` is
  atomic "for a future status probe" that doesn't exist; `atoi` at ~10
  sites with no validation (`std::from_chars`); `Dex::species` prefix
  walk silently resolves typos to unrelated species; `Config::load` has
  no range validation; `Dex::load` schema errors lose the file name;
  `SendQueue` destructor can block `n × 650 ms`; `battles_[msg.room]`
  default-constructs a battle for any unknown room.

### Comments

- Provenance that belongs in git/docs: ~30 session/game references in
  the agent files alone ("S25 seq230/233/242", "S26 g71", "S31 g154",
  "b15-class", "9-HP Moltres", "Dunsparce Coiled to +6", "one Salazzle",
  "Cosmic Power Deoxys", "Veluza", "Lapras", "Smeargle", "Drifblim",
  "Gengar", "14 agent checks caught it", "Value-head v1 REVERTED"), plus
  calc.cpp's usage statistics ("3146 real Knock Offs", "92.5% of 255
  Triple Axels"), battle_state's ("9 games hit in S31, 8 lost"),
  mcts/endgame change-logs ("was 200k", "half what it was").
- Stale/contradicting: `search.h` says `usedOnceMoves` covers Belly
  Drum/Fillet Away/Clangorous Soul, and 100 lines earlier says it does
  not (code: `noretreat` only); `SimState::turn` "only consumed by the
  policy prior" (leaf_eval reads it); path `bot/leaf_eval.h`; generator
  names `s38_export.py`/`im2_export.py`/`vh_export.py` on the three net
  headers (real: tools/ml/export_*.py); `smart_agent.h` "Public for
  tests" on `sweepPenalty` (no test) and "tests use it" on `seed()`
  (never called); "maximin's worst-casing gives a pessimistic offset"
  (production is MCTS); `calc.h` Expert Belt reads `effectivenessSteps`
  (it doesn't); `battle_state.h` "(max 4)" moves (handleReplace can push
  more); the essay explaining a crash in the band-driven path the band no
  longer drives; `request.cpp`'s un-indented 50-line try body.

### Docs (verified against code)

CLAUDE.md wrong/stale: choose() "~1200" (1508); "still open:
Encore/confusion sim modeling, |replace| Illusion ledger, priority-
finisher guard asymmetry" — Encore/confusion ARE simulated
(`defender.encored`, `encoreTurns`, confusion timers), `|replace|` has
`handleReplace`, the finisher got Sub/sleep/priority guards (only the
accuracy/tera asymmetry remains); "Zoroark ledger migration" listed as
deferred and done; `pickGuard` (fix15G) names nothing in the tree;
"As of 2026-08-11" heads a ledger dated 08-16..08-26; Future Sight's
legality window IS tracked (only the delayed landing is missing);
Pressure PP "DONE" filed under "Deferred"; the damage-model fidelity
figure (0.886 / 2.3pp) predates the calc rewrite and isn't marked so;
the architecture map omits `calibrate_winprob.py`; CRLF list omits 4
files; 20 pre-fix15 binaries in ab/bin are unmentioned.

README: "8 ctest suites" twice (9; `request-test` missing); size bounds
understated. `docs/review-2026-08-11.md` STILL OPEN: Encore/confusion,
|replace|, finisher — fixed, unannotated. ROADMAP annotations: Serene
Grace/sand chip/terrain ARE in the sim; pivots are not "plain damage";
Zoroark ledger done. strategy.md's "Not yet implemented" list is mostly
implemented and its "max 1 double-weak" is contradicted by
randbats-generation-rules.md without a mark. `round1-plan.md` has zero
residual value. `tools/ops/README.md` points at "resume recipes in
CLAUDE.md" that don't exist; `paired-launch.ps1`'s header example is a
run that never happened. Memory `ml-pipeline-plan.md` is a journal
naming scripts, thresholds and stages that no longer exist; MEMORY.md
says "1700+ replays" (5000). `architecture-review-2026-08-26.md` and its
memory entry are untracked.

Duplication across docs: fix28 described 4x, fix30 5x, fix25's 1v1
numbers phrased 3 ways (33/17, 36/28, 35.8%), the ±50-60 Elo environment
term 4x, machine-sleep note 3x, stochastic-solver scope 4x, champion
history in the ledger with four "current champions" none marked
superseded.

Proposed doc structure: CLAUDE.md 458 → ~180 lines (build/test,
architecture map, 15-line pipeline summary, invariants, validation
rules, closed lanes, operations, "current state" with ONE open item);
new `docs/history.md` (lineage + every RESOLVED ledger item + champion
timeline as one dated table + measured baselines) and `docs/known-gaps.md`
(the single list of what sim/model/agent don't do — every other doc
points here); `docs/pipeline.md` for the full stage text; archive
ROADMAP/strategy/round1-plan/review-2026-08-11 (after moving its 6
surviving open items) under `docs/archive/`; retire the
`ml-pipeline-plan` memory to two index lines.

## Not problems (checked)

Python: no unused imports, no bare excepts, all CLIs have main guards.
No disabled or commented-out tests. Tracked `data/*.json` is 1.5 MB.
`using namespace` only inside one function body. config.example.json and
README's config table match config.h key-for-key. Every identifier CLAUDE.md
names exists except `pickGuard`; champion.exe is byte-identical to
botFix30.exe (SHA-256 prefix 5c3bdfd6372d).

## Suggested order

1. Repo hygiene commit: untrack JSONL, `.gitattributes` + normalize,
   `.clang-format`/`.editorconfig` + one format commit, whitespace strip,
   `.gitignore` gaps, delete `stop.grind`.
2. Dead-code deletion commit (items 2-4, 17, the write-only fields) —
   pure deletions, tests as the pin.
3. Dedup commits per area (5-6, 8-13, 16) — each behaviour-preserving,
   mutation-tested where a divergence was found (item 5's two).
4. Docs: the CLAUDE.md cut + history.md + known-gaps.md.
5. The splits (14, 15) and test infrastructure (18) ride along with the
   architecture Phase 0/1 work, which touches the same functions.
