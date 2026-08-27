# pokemon-showdown-bot

C++20 bot that plays **gen9randombattle** on the rated Pokémon Showdown ladder
(wss://sim3.psim.us). Main account `ExistingBalance376`, challenger/paired
account `ExistingBalance377` (both unregistered guest names, empty password).
Long-term goal: break 1400/1500 Elo. Measured level as of 2026-08: ~1330-1440
implied strength depending on the week (see "Measurement" — that spread is the
environment, not the bot).

## Build & test

- **Build with the PowerShell tool, never the Git Bash tool** — msys2 g++
  silently produces nothing under Git Bash here.
- CMake + Ninja, MinGW (msys2 ucrt64), statically linked:
  `cmake --build build/release -j 8` (configure once:
  `cmake -S . -B build/release --preset mingw-release`).
- Tests: `cd build/release; ctest` — 9 suites (dex, battle-state, calc,
  search, agent, send-queue, mcts, policy-prior, request), sharing
  `tests/check.h` (CHECK / finishSuite / loadDexOrFail) and
  `tests/fixtures.h`. All green is the bar for any commit, and so is a
  warning-free build (`-Wall -Wextra -Wshadow` propagate from bot_core).
  Fixes to decision logic should be **mutation-tested**: temporarily
  invert/neutralize the change and confirm specific checks fail.
- Line endings are LF everywhere (`.gitattributes` `* text=auto eol=lf`,
  `.editorconfig`; the old per-file-CRLF rule was retired 2026-08-26).
  Style is `.clang-format` (Google, 100 cols, 4-space, regrouped includes);
  the binary is the pip `clang-format` package (`site-packages/clang_format/
  data/bin/clang-format.exe`) — run it on touched C++ files. The Bash tool
  mangles backslash escapes in heredocs — use script files or the Edit tool.
- `showdown-bot --version` prints the git hash the binary was built from
  (`generated/version.h`, refreshed every build); record THAT in the
  lineage, not hand-copied SHA prefixes. `-DBOT_WERROR=ON` (off by default)
  makes the compiler enforce the warning-free bar.
- Game data: `scripts/update-data.ps1` merges Showdown's `sets.json` (the
  generator's input) with pkmn's item lists via `scripts/merge_randbats.py`;
  `scripts/schedule-update-data.ps1` registers a monthly Task Scheduler
  refresh; the bot warns at startup when the sets are >45 days old.
- Commit messages: no Claude co-author trailers. Write the message to a file
  and use `git commit -F` (PowerShell here-strings mangle multiline `-m`).

## Architecture

Everything below `src/` compiles into ONE static library, `bot_core`
(CMakeLists) — test targets and offline tools link it; `showdown-bot` adds
`main.cpp`, `battle_manager` and the network layer on top.

```
src/net/        websocket client, login (guest assertion), send queue
src/protocol/   |line| parser -> Message{room,type,args}; fromTag() helper
src/battle/     battle_state   observed state from protocol (their side)
                battle_manager battle lifecycle, search/challenge loop, workers
                calc           damage calculator (mirrors sim rounding exactly)
                opponent_model randbats set inference + world sampling
                request        parses |request| JSON (our full side)
src/bot/agent/  smart_agent.cpp        choose() pipeline, buildRootSim (the
                                       public root import), pWin plumbing
                                       (the brain's spine); readout() = the
                                       DecisionReadout of the last decision
                gates.h                Gates: gate_* on/off switches for every
                                       heuristic stage (docs/gates.md)
                smart_agent_threat.cpp threat sizing, tera discipline,
                                       sweep/wall analysis
                smart_agent_switch.cpp switch candidate scoring (pickSwitch)
                smart_agent_worlds.cpp sampled opponent worlds (sampleWorld)
                smart_agent_internal.h shared free helpers (header-inline)
                effective_agent, random_agent  baseline agents
src/bot/search/ search.cpp             evaluation, action gen/filter, maximin
                search_sim.cpp         the turn simulator: applyMove,
                                       applySwitch, endOfTurn, replaceFainted,
                                       applyTurnPrelude, simulateTurn(Forced)
                search_internal.h      helpers both search TUs share
                mcts           MCTS-DUCT over one sampled world
                endgame        exact solvers (chance-free <=2v2, stochastic 1v1)
src/bot/eval/   policy_prior   imitation-net prior over THEIR actions
                policy_net.h   exported 47-feature MLP (im2 pipeline)
                win_prob       logistic v->P(win) calibration (AUC .77)
                (the closed leaf-net lane was removed from the tree in
                Step 2; branch archive/leaf-lane 5083d61 keeps it)
src/bot/        decision_log   decisions.jsonl writer (schema 2)
                decision_readout.h  DecisionReadout / Stage: what one
                               decision reports (stage id, reason, v/d,
                               candidate table, world seeds, vetoes)
src/data/       dex loader for data/*.json (pokedex, moves, randbats, ...)
src/util/       config (json), id normalization, parallel.h (parallelFor)
tools/          replay_extract + sim_fidelity + policy_featurize +
                golden_replay (C++, built by CMake); audit/ (session.py
                library, audit.py + paired.py
                CLIs); ml/ (train_policy.py + export_policy_net.py for the
                policy net) — see tools/README.md
ab/             run-ab.ps1 local A/B harness + vendored Showdown server + bin/
ml/             replay corpus (5000 games), imitation rows
tests/          the 9 suites (+ check.h / fixtures.h shared plumbing)
```

## The per-turn decision pipeline (smart_agent::choose)

Order matters; earlier stages preempt later ones.

1. **Forced situations** — wait / team preview / forced switch, recharge,
   a trapped mon with a single usable move ("forced: only move").
2. **Guaranteed-KO shortcut** — only when the KO is provable (worst case
   over their possible abilities AND items, Focus Sash included) and vetoed
   by: a Substitute, sleep/freeze, Ditto, revealed EQ-immune bench mon with
   no answer move, their unspent tera able to blank it (Magnezone may roll
   tera Flying), Triage / union recovery healing through it, 15% damage
   headroom when slower. A gKO never proposes tera.
3. **Priority finisher** (Sucker Punch excluded — target must be attacking;
   never asleep / frozen or behind a Substitute; our effective priority —
   Grassy Glide / Gale Wings counted — must beat their best lethal one).
4. **Sack logic** — scored sacks with a 2-sack-per-mon cap that counts both
   pickSwitch sacks and search-chosen switches into doomed mons; revenge
   switch (Sucker Punch never earns the priority revenge tier); trapped
   vetoes every switch row in the root sim.
5. **Stochastic endgame solver** (`endgameSolve1v1`) — at most 3 living mons
   total (1v1, 2v1, 1v2), everything revealed: chance is *enumerated*
   (act-chance, accuracy, speed ties, KO-straddling damage rolls, and
   Protect success — certain fresh, 1/3 consecutive, conditioned on the
   protector acting — become probability branches over real states via
   `simulateTurnForced`), values are honest win probabilities, and it
   preempts **even on losing sheets** (best available gamble). Switches are
   deterministic clicks; a faint's replacement is forced with one bench mon.
   ~13% of games end 1v1 (solver measured 33% vs 17% conversion, paired v3);
   2v1-ahead WR was 67.4% pre-extension.
6. **Chance-free <=2v2 solver** (`endgameSolve`) — exact 0/1 only on provably
   diceless lines, heuristic sigmoid leaf otherwise; may preempt only with a
   sheet >= 0.5 (its sub-0.5 sheets are usually EV artifacts).
7. **MCTS** — K=8 sampled opponent worlds (`sampleWorld`), 6000ms budget split
   across worlds (the worlds CAN run on a thread pool — `search_threads`,
   0 = logical CPUs — each with its per-world budget: ~1.3 s wall clock at
   ~58% of the serial iteration count on this 8-CPU box. **Shipped default
   is 1 (serial, 7.7 s / 100%)**: banking the wall clock as time or nodes
   is a pre-registered experiment, not a side effect of fix31. Results are
   aggregated in world order so the root table is bit-identical either way
   under a fixed `seed`), depth cap 12, open-loop (every visit re-simulates the turn
   with sampled chance). Leaves: `sigmoid(0.0125 * (evaluate(s) - rootEval))`.
   Our side UCB1; their side PUCT (c=1.25) with the imitation prior. Root
   aggregates **policies, never values**, across worlds: each world's joint
   child table is solved by regret matching (RM+) into an equilibrium mix
   (fix28), the world-averaged mix is sampled with a 0.10 floor (collapses
   to the top-weight row when their active's sweep census > 80; non-best
   picks are tagged "search mix" in the decision log, ~15% of decisions).
8. **Emission discipline** — anti-churn (repeat switch needs calibrated
   ΔP(win) > 0.04 over best move), tera gates (probability-unit, e.g. blocked
   at P < 0.10), win_prob logging.

### The internal game model (search::SimState / simulateTurn)

- `simulateTurn(s, ours, theirs, dex, rng)`: `rng == nullptr` = EV mode
  (deterministic; chance smeared into expected values — what maximin and the
  threat helpers use). Non-null = sampled mode (accuracy, rolls, full-turn
  status loss, confusion, Protect actually roll — what MCTS playouts use).
- `simulateTurnForced` = both clicks' dice pre-decided (`ForcedClick`), used
  only by the stochastic solver. All three run ONE `runTurn()` (audit
  2026-08-26): EV mode keeps a deterministic us-first speed tie, sampled
  mode flips a coin, forced mode branches it.
- EV mode **lies about coin flips** by construction. Anything that claims
  exact 0/1 values must either prove the line diceless (chance-free gate) or
  enumerate the dice (1v1 solver). This is the fix10/fix12 lesson; treat any
  new exact-value pathway with the same suspicion. Since the audit the
  chance-free gate also honours the roll slack of EARLIER smeared hits
  (`SimMon::hpUncertainty`): a KO is exact only when the low roll clears the
  high end of that band.
- Turn-counted state the sim tracks (0 = unknown / never expires, which is
  what the root imports for durations the protocol does not expose):
  counted sleep (Rest = 2 failing turns; a root-observed sleep keeps the
  0.45 act chance and wakes on acting), the Protect stall counter (1, 1/3,
  1/9 ... conditioned on the protector acting), Choice locks, Encore /
  Taunt / confusion / Yawn timers, Tailwind 4, screens 5/8, weather /
  terrain 5, Trick Room 5, turns on the field (Fake Out / Speed Boost).
  Items react (Knock Off removal, Trick, berries, Sash, Balloon, Weakness
  Policy, White Herb, Booster Energy), pivots bring in the greedy
  replacement, damage is floored to whole percent. Still NOT modeled:
  Future Sight's delay, Perish Song, partial trapping, random crits,
  Sleep Clause. See docs/audit-2026-08-26.md for the full list.

### Opponent modeling

- `battle_state` accumulates everything revealed (species, moves + **per-move
  click counts** for PP, items incl. `lastItem` after knock-off/consumption,
  ability, tera, boosts, hazards). `[from] ability:` sourced move lines (Magic
  Bounce/Dancer) touch nothing; move-sourced `[from]` lines (Sleep Talk
  callee, locked continuation) reveal but don't spend PP and aren't decisions
  (`OppActionRecord::called`). Struggle is never a revealed move.
- `predictSet` filters randbats roles by everything revealed — item evidence
  is the ORIGINAL item (`ObservedPokemon::originalItem`; a Tricked-in item
  says nothing about the set); `role.items` IS complete (verified 101/102 —
  do not re-port the generator's item rules, see memory). PP-exhausted moves
  are filtered **at this source**, so every consumer sees it.
- `sampleRevealedSet` (moves + ability + item from ONE role: Setup roles
  force one setup move, Bulky roles one generator recovery move — never a
  drain move) and `sampleHiddenTeam` (species prior per FAMILY, then forme;
  the generator's team rules) build concrete worlds. A transformed
  (Imposter) mon keeps the root's copied moveset — `sampleWorld` must not
  resample it; a knocked-off item is never re-issued; the Zoroark world is
  only built when a Zoroark set fits the active's reveals.
- ONE definition of "setup move": `search::isSetupMoveId` (the generator's
  SETUP list). The dex folds guaranteed self-boost secondaries (Rapid Spin
  +1 Spe) into `selfBoostSum`, so `selfBoostSum > 0` is NOT "setup".
- Live profile (`OpponentProfile`): pivot/setup/status/threat-pivot rates from
  this opponent's real decisions, Bayesian-shrunk to population rates.
  **Stay-streak conditioning**: P(they switch) is scaled by how many turns
  their active has already stayed (measured table, 7x range, the single
  biggest validated gain: fix15, +73 Elo vs fix12 at p=0.005 across ~1250
  games).

## Validation methodology (hard-won; do not regress)

- **Local pool** (`ab/run-ab.ps1 -BinaryA .. -BinaryB .. -Games 60
  -Concurrent 3`): fast gate. Standard gauntlet = 2 legs vs
  recent champions; losing a leg blocks ladder. 60 games resolve ~±12%; a
  feature touching a small game-fraction will read even — add a **conditional
  analysis** (e.g. record in games reaching 1v1, entry-pwin calibration)
  before concluding anything.
- **Ladder sessions carry a ±50-60 Elo environment term** (same binary
  measured 1375 and 1439, p=0.013). NEVER compare builds across sessions.
  Session-level implied strength (from replay opponent ratings) is
  level-tracking only.
- **Paired runs** are the real judge: two accounts, two binaries, same time
  window, `concurrent_battles: 2` each (the per-IP limit is ~12 battle starts
  per 3 min shared across accounts), both binaries MUST have the search-retry
  fix (fix22+), accounts band-matched. The difference of implied strengths
  cancels the environment term.
- **No shipping on noise** (fix10 postmortem): no n=60 GXE spikes, no p>0.05
  "wins". Pre-register decision rules before running experiments. Retract
  publicly when a measurement was an artifact — three sim-fidelity artifacts
  (post-faint attribution, Trick items, KO clipping) each made the bot look
  broken when it wasn't.
- **Stop-losses**: grind watchers create `stop.grind` (in the bot's working
  directory) on WR < 0.40-0.42 after 120-150 games; the bot drains current
  battles and exits cleanly on seeing it.

## Closed-by-measurement ledger (do not reopen without new evidence)

Details in auto-memory (`~/.claude/.../memory/`): compute scaling (think-time
and worlds saturated), static position->P(win) eval (3 attempts), **leaf
distillation** (net+eval tracks search values at sd 60 vs 93 offline, null in
play — the correction a net learns from root values is what search adds by
depth; REMOVED from the tree in Step 2 of the 2026-08-26 plan — branch
`archive/leaf-lane` 5083d6134a3e553637a09e223ce6d1e634deaa42), the randbats item-rule
port (measurement bug), adaptive time, 12s/16-world/24-world budgets. Damage
model measured healthy: envelope containment 0.886, median error 2.3pp
(tools/sim-fidelity — beware its past artifacts, all fixed in-tree).

## Operations

- **Grind config** (positional arg, NOT --config):
  `{"username": "...", "password": "", "format": "gen9randombattle",
  "agent": "mcts", "search_time_ms": 6000, "sample_worlds": 8,
  "max_battles": 400, "ladder": true, "concurrent_battles": 2-5,
  "data_dir": "C:/ProgramFolder/pokemon-showdown-bot/data", "set_timer":
  true}`. Optional: `"seed"` (0 = random; per-room agents get seed + k, and
  with `"search_iterations": N` > 0 every decision is a pure function of
  position + seed — golden replays), `"search_threads"` (default 1; 0 = logical CPUs),
  `"gate_*"` (docs/gates.md; all true = shipped behaviour). Each bot
  instance needs its own working directory (decisions.jsonl and stop.grind
  live in cwd).
- Rating API (`pokemonshowdown.com/users/<name>.json`) has been 404ing for
  these accounts; ratings come from replay `|player|`/`|raw|` lines instead
  (replays auto-uploaded per game; fetch `replay.pokemonshowdown.com/<id>.json`).
- **Audit tooling is in-repo** (`tools/audit/`): the standard post-session
  report is `python tools/audit/audit.py --log <grind-out.txt> --cache <dir>
  --bot <account> [--decisions <path>]` (each bot instance's decisions.jsonl
  lives in ITS working directory — `--decisions` defaults to the cwd's; no
  account name is baked in), and paired-run comparison is
  `tools/audit/paired.py`. decisions.jsonl rows (`schema: 2` since Step 2):
  per-decision state (actives, boosts, hazards, alive counts, hidden),
  `stage` (pipeline stage id: gko / priorityFinisher / sack* / endgame1v1 /
  endgameChanceFree / mcts / mctsMix / fallback ...), the `reason` string,
  `v` (root search value) and `d` (v - rootEval) — **null** on shortcut rows
  (they were 0 before schema 2), `pwin`, `mixedPick`, and for search rows
  the root `candidates` table [{key, visits, mixProb (world-summed),
  avgScore, worlds: [{visits, avgScore, mixProb} per sampled world]}],
  `chosen` (the played row's key), `worldSeeds`, `worldIterations`,
  `vetoedSwitches`. Golden replays: `build/release/golden-replay data
  out.txt` dumps seeded synthetic positions through every stage
  (`--bench T` times one full-budget decision on T threads); two builds are
  behaviour-identical iff the dumps match.

## Binary lineage (ab/bin/)

- fix15G: stay-streak prior (the validated strength gain) + pickGuard.
- fix19: + Knock Off 1.5x, Facade, Acrobatics itemGone, Triple Axel/Kick.
- fix21: + opponent PP tracking, [from]-source discrimination, Ditto
  sampleWorld fix, decision-log `called`, review fixes.
- fix22: + search-retry (rate-limited /search recovery) + gated leaf net.
- fix23: + stochastic 1v1 endgame solver. Champion 2026-08-16 to
  2026-08-18 (paired v3 vs fix22: overall null at p=0.816, 1v1 conversion
  33% vs 17% at p≈0.07 — promoted as the no-downside superset).
- fix24: + the 28 deep-review bug fixes (sim rules, calc, manager, agent;
  docs/review-2026-08-11.md). Gauntlet PASSED 2026-08-16: 28-32 vs fix23
  (p=0.70), 30-30 vs fix21 (p=1.0) — both even, cleared as the base for
  the next feature round.
- fix25: + 2v1/1v2 stochastic solver scope + Protect-success enumeration
  (on fix24). Champion 2026-08-18 to 2026-08-25 (paired v4 +16 Elo p=0.52,
  endgame conditionals aligned).
- fix28: + MCTS root regret-matching equilibrium mix (on fix25; fix26/27
  were nulled/rejected experiments). Champion 2026-08-25 to 2026-08-26
  (gauntlet 34-26/32-28; paired v6 +57 Elo at p=0.027 -- significant).
- fix29: + base engineering on fix28: |nametaken| login retry with
  backoff, finished-room erase + tombstone in battle_manager, Pressure's
  2x opponent-PP drain. No strength thesis. Gauntlet PASSED 2026-08-26:
  30-30 vs fix28 (p=1.0), 33-27 vs fix25 (p=0.52); search-mix rate
  12.5%/13.9%. Champion for one day on 2026-08-26 (hash 04AE4A0A8CF8),
  superseded by fix30 the same day; never ladder-validated on its own.
- fix30: the 2026-08-26 deep-audit tree (docs/audit-2026-08-26.md): the
  calc, simulator, solvers, MCTS child keying, agent guards, opponent
  model, battle_state and manager fixes in one binary. Correctness
  thesis, not a single-feature one. Gauntlet PASSED 2026-08-26: 31-24 vs
  fix29 (p=0.42), 31-28 vs fix28 (p=0.79; pool runs 20260826-122101 and
  20260826-133059); search-mix 14.3%/13.3%, zero choose() exceptions.
  **CHAMPION as of 2026-08-26** (champion.exe =
  botFix30.exe, hash 5C3BDFD6372D). Its ladder validation wants a paired
  run vs fix29 — it is the largest behaviour change since fix15.

## Measured baselines to beat

1v1 endings: 13.2% of games, 35.8% WR pre-fix23 (fix25 measured 36% vs
fix23's 28% in paired v4). Blown leads: ~19-25% at pwin>=0.7 per session.
Long games: raw "25+ turns ~25-34% WR" is HALF selection artifact (forfeit
asymmetry — see docs/longgame-mining-2026-08-18.md); the position-conditioned
residual is ~10pp, driven by opponent setup while we lead, undiscounted
hidden-mon/banked-tera optionality, and multi-mon cleanup misevaluation.
A +1-mon lead at turn 25 converts only 41%. Best human randbats GXE is ~94%
— "never loses to weaker players" does not exist in this format; strength
and consistency are the same variable.

## State: where everything lives on disk

- **`archive/decisions-sessions22-37.jsonl`** (git-ignored; untracked
  2026-08-26, history before commit 3293d0d still has it) — every decision
  of every single-bot ladder session on the main account (~130k rows,
  sessions 22-37); `archive/ml/imitation_rows*.jsonl` likewise. Each bot
  instance writes `decisions.jsonl` + reads `stop.grind` in its **own
  working directory**, so paired-run decisions are NOT in that file.
- **Session data from the 2026-08 sessions** (grind logs, replay caches,
  paired-run directories, legacy audit scripts, ML artifacts) lives in the
  Claude session scratchpad:
  `C:\Users\sgupt\AppData\Local\Temp\claude\c--ProgramFolder-pokemon-showdown-bot\e650a5f2-53e7-45f5-a484-14c9035cd74e\scratchpad\`
  - `grind-out22.txt` … `grind-out37.txt` — per-session bot stdout (the
    `[battle] WON/LOST` lines the audit parses)
  - `r33-*.json` / `r34-*` / `r35-*` / `r36-*` / `r37-*` — replay caches per session
  - `acctA\` / `acctB\` — paired-run homes: `grind.json` (config), `out*.txt` /
    `err*.txt` (numbered per attempt; v3 = `out4.txt`), `pid`, own
    `decisions.jsonl`, `replays\` cache
  - `sNN_*.py`, `im2_*.py`, `s38_*` — the pre-consolidation script history
    (superseded by `tools/`, kept as provenance), `s38_model.npz` (leaf net)
  - NOTE: a NEW Claude session gets a DIFFERENT scratchpad path. Durable
    artifacts belong in the repo; treat this path as a historical archive.
- **`ab\logs\run-<stamp>\`** — every pool A/B: `botA/B-out.log`, per-side
  `A\`/`B\` working dirs (configs + decisions), server logs.
- **`ab\bin\`** — frozen binaries (lineage above) + `champion.exe`.
  **champion.exe is fix30** (the audited tree, promoted 2026-08-26 after a
  clean gauntlet; fix28 remains the last paired-validated strength step).
- **Auto-memory** (`C:\Users\sgupt\.claude\projects\c--ProgramFolder-pokemon-showdown-bot\memory\`)
  — the closed-lane verdicts (compute, static eval, leaf distillation,
  environment drift). Read before proposing eval/compute work.
- Accounts: `ExistingBalance376` (main, ~1330-1440 band), `ExistingBalance377`
  (challenger, ~1250 band). Both UNREGISTERED guest names — no password;
  don't advertise them.

## In flight + agreed next steps (status ledger — update when it changes)

As of 2026-08-11:

1. **RESOLVED 2026-08-16: paired run v3** — fix23 (A/376) vs fix22 (B/377),
   ~400 games/side across 4 attempts (out3-out6 in acctA/acctB). Verdict:
   **overall null** (A implied 1332±18, B 1338±18, paired diff -6 Elo,
   p=0.816); **1v1 conversion favors fix23** (33.3% [18/54] vs 17.4% [8/46],
   two-prop p≈0.07; reach rates 13.4%/11.5% match the 13.2% baseline). A
   ~16pp gain in a 13% bucket ≈ 14 Elo, inside the run's sd 25 — conditional
   and headline are consistent. **Champion decision: fix23 promoted**
   (superset of fix22, equal overall, mechanism-consistent conditional, no
   harm evidence); champion.exe = botFix23.exe as of 2026-08-16. NOTE:
   botFix23r.exe is a later rebuild, not part of this measurement.
2. **RESOLVED 2026-08-18 (historical): 2v1/1v2 solver extension (fix25)** — stochastic solver scope
   widened to <=3 living mons + Protect-success enumeration (fixes a fix23
   solver gap: damage previously sailed through Protect in forced mode;
   mutation-tested). Gauntlet PASSED 2026-08-18: leg 1 vs fix23 33-27
   pooled (17-19 + 16-8; runs 20260816-215112, 20260818-000624), leg 2 vs
   fix21 33-27 (run 20260818-002701). Pool conditionals: fix25 won 75%
   (30/40) of its <=3-mon endgame games, 2v1-ahead 89.7% (26/29).
   **Paired v4 RESOLVED 2026-08-18** (fix25 A/376 vs fix23 B/377,
   ~400/side, out7.txt): headline +16 Elo for fix25 (A implied 1350±18 vs
   B 1333±18, p=0.515 — inside noise, consistent with the ~14 Elo
   predicted effect); ladder conditionals all directionally fix25:
   reach<=3 40.2% vs 33.7%, 2v1-ahead 66.7% vs 58.7%, 1v1 36.2% vs 28.0%.
   **fix25 PROMOTED to champion** (superset + passed gauntlet + positive
   headline + three aligned conditionals; champion.exe = botFix25.exe).
   **Long-game weakness MINED 2026-08-18** (docs/longgame-mining-2026-08-18.md):
   ~half the headline was forfeit-asymmetry selection (wins end early by
   opponent forfeit, losses run long — never use raw length-bucketed WR);
   real mechanisms, ranked: opponent setup converting while we're ahead
   (~4-5% of games), leads not discounted for hidden mons + banked tera
   (~2-3%), multi-mon cleanup misevaluation — 5v1 alive lead at sliver HP
   priced 0.99 vs a healthy sweeper (~1-1.5%). First attempt (fix26,
   census-side cleanup term) NULLED and reverted 2026-08-18 — headline
   26-34/29-31, conditionals negative; see the attempt log in
   docs/longgame-mining-2026-08-18.md before retrying (next attempt should
   live OUTSIDE the census, whose value feeds the >80 band-collapse and
   sack gates). Mechanisms remain valid and unaddressed.
   **Other levers still open**: opponent-model/search integration;
   never-ahead grinds (12% of games at 7.5% WR) are decided turns 2-10 —
   separate early-game mining wanted.
3. **RESOLVED 2026-08-18: im2 pipeline rebuilt in-repo** (the original
   scripts were lost with the old scratchpad): shared C++ featurizer
   (src/bot/eval/policy_features.*, ONE implementation for live inference
   and tools/policy_featurize) kills the train/serve skew by construction;
   tools/ml/train_policy.py + export_policy_net.py complete the loop.
   Refactor golden-pinned bit-identical; retrained-on-v3 net scores 0.329/
   0.631 held-out (shipped net: 0.318/0.628). Shipped policy_net.h
   unchanged — a retrained net is a ready A/B candidate (grow the corpus
   with ml/scrape.py first; rating-conditioning is the untried lever).
   (The agent-test "flake" at 1814 is FIXED 2026-08-18: it was a stale
   pre-fix25 fixture — 2-ours-vs-1-theirs now correctly belongs to the
   stochastic solver, so the chance-free never-preempt check needed a
   genuine 2v2; 0/6 failures after.) NEXT: fix27 candidate = fix25 +
   policy_net v4 (retrained, 5000-replay corpus, held-out 0.338/0.645 vs
   shipped 0.318/0.628). Gauntlet MIXED 2026-08-18: leg 1 vs fix25 32-28;
   leg 2 vs fix23 pooled 55-65 (45.8%, one game above the pre-declared
   45% block line after a 60-game extension); >=15-decision conditional
   flat-negative (45.3% vs 52.2%). **Paired v5 RESOLVED 2026-08-20:
   fix27 REJECTED** — full 400/side across 5 attempts (out8-out12;
   fragmented by a network outage and machine sleep, all games banked):
   A(fix27) implied 1339±18 vs B(fix25) 1385±18, **paired diff -46 Elo
   (z=-1.80, p=0.073)** — the most negative paired result recorded.
   v4 net reverted (policy_net.h restored to shipped; golden pins
   re-verified byte-original; the featurize/train/export tooling and the
   5000-replay corpus stay). **fix25 remains champion.** POLICY-LANE
   LESSON (2nd offline!=play confirmation, now on the prior side):
   +2pp held-out imitation accuracy from 2.5x data made the PRIOR WORSE
   in play — accuracy on human-predictable decisions is not prior
   usefulness to MCTS. Before retrying: change the objective (weight
   decisions by search disagreement, or rating-condition), not the
   data volume. Machine-sleep note: overnight runs need sleep disabled
   (3 of 5 v5 fragments were sleep/outage-caused; hung bots after wake
   need killing — nametaken ghosts clear in ~5-90 min).
   **RESOLVED 2026-08-25 (historical): fix28 = fix25 + MCTS root regret-matching** (commit
   f0928fe): the root's joint child table is now a real payoff matrix;
   RM+ solves it into an equilibrium mix per world, world-averaged
   (policies, not values), sampled with a 0.10 floor in place of the
   0.75-of-best visit band; >80-census collapse and all downstream gates
   unchanged. Gauntlet PASSED 2026-08-21: 34-26 vs fix25 (p=0.37), 32-28
   vs fix23 (p=0.70); mixed-pick rate 11.5% (in the 5-15% window). Paired
   v6 RESOLVED 2026-08-25 (fix28 A/376 vs fix25 B/377, ~400/side across
   3 stretches, logs out13+out15+out16 / out13+out14+out16): **fix28
   +57 Elo (A implied 1356+/-18 vs B 1299+/-18, z=+2.22, p=0.027)** --
   the first significant paired win since fix15's stay-streak prior.
   Ladder mixed-pick rate 15.1% (window edge). **fix28 PROMOTED to
   champion** 2026-08-25 (champion.exe = botFix28.exe, hash-verified).
   The exploitability thesis held: equilibrium mixing paid on the ladder
   where adapting humans live, after reading even in the bot-only pool.
   BASE ENGINEERING DONE 2026-08-25: bot-side login retry with backoff
   on |nametaken| (exit-on-nametaken cost 5 restarts across v5/v6) --
   `net::LoginRetry` (60s doubling to a 600s cap, `login_retry_max`
   default 24 ~= 3.5h, `login_retry_base_s`; registered/banned/locked
   rejections still exit), re-/trn with a fresh assertion from the main
   loop; live-verified against a same-name ghost. paired-launch.ps1's
   100s-restart loop is now a fallback, not the mechanism. Bundled with
   the battles_ erase and Pressure PP fixes as fix29; gauntlet passed
   2026-08-26 (30-30 vs fix28, 33-27 vs fix25), promoted as base. Sanity metric: "search mix" decision-log tag rate (mix picked a
   non-visit-best row) expected 5-15%; >40% means the sparse joint table
   is noise-dominated. Exploitability changes show on the LADDER (humans
   adapt in-game); a flat pool result is not disqualifying by itself.
   **Deferred engineering** (each wants its own pass): decomposing choose()
   (~1200 lines) into pipeline-stage members; review deferrals from the PP
   round (Struggle ⇒ all-moves-unselectable inference, Zoroark ledger
   migration; **Pressure's 2x PP drain DONE 2026-08-25** — our announced
   ability is tracked from |-ability| on our side, a parallel
   `moveUsesPressured` ledger counts clicks made into it, and ppExhausted
   charges them for every move except self/ally-targeted ones via the new
   dex flag `targetsSelfOrAlly`; mutation-tested both halves); remaining
   open items from the 2026-08-11 deep review
   (docs/review-2026-08-11.md — 29 of 36 findings FIXED in-tree with test
   coverage; **battles_ growth FIXED 2026-08-25** with a |deinit| erase +
   closedRooms_ tombstone; still open: Encore/confusion sim modeling, the
   |replace| Illusion ledger, priority-finisher guard asymmetry).
   The fixed batch passed its gauntlet 2026-08-16 as fix24 (both legs even;
   see binary lineage) — cleared for feature work on top; ladder use still
   wants its own paired validation.
4. **DEEP AUDIT 2026-08-26** (user request: "audit everything, be
   skeptical"): nine parallel reviewers over every subsystem (~250
   findings), fixed on branch `audit/brain` in six commits plus two merged
   side branches — see docs/audit-2026-08-26.md for the per-subsystem
   list, what was deliberately left alone, and the known imprecisions.
   Headline mechanics that were simply wrong: Freeze-Dry vs Water 0.5x,
   poison 1/16, Rapid Spin never clearing hazards, Intimidate blocked by
   Unaware, the tera 60-BP floor on Population Bomb (3x), MCTS child
   nodes indexing another active's move list after a KO, a reconnect
   replaying the whole log into the live state, an uncaught exception in
   choose() ending the grind. The binary is fix30; its gauntlet vs fix29
   PASSED (31-24 vs fix29, 31-28 vs fix28; promoted to champion). NEXT: a
   paired ladder run fix30 (A/376) vs fix29 (B/377) with the endgame
   conditionals (tools/audit/conditionals.py paired) — the pool leg is a
   regression gate only; this is by far the largest behaviour change since
   fix15 and only the ladder says whether it is a gain.
5. **The 2500 question** (user asked; honest answer): not reachable with this
   architecture. 1375→~1600 = current loop; beyond ~1900 = self-play RL
   (imperfect-info + simultaneous-move — CFR-style, not vanilla AlphaZero).
   Revisit only after the incremental loop visibly flattens WITH correct
   (paired) measurement.
6. **MASTER PLAN 2026-08-26** (docs/master-plan-2026-08-26.md — closes the
   four audits; every finding assigned to one step). **Step 0 (repo
   hygiene) DONE 2026-08-26** in eight commits: audit docs committed; the
   ~500 MB JSONL untracked into `archive/`; `.gitattributes`/`.editorconfig`/
   `.clang-format` + one formatting-only commit; `BOT_WERROR` option,
   `--version` from the git hash, data-age warning; audit/ops tooling
   defaults; `gen9randombattle.json` rebuilt from sets.json + pkmn items
   (the audit's 6 stale levels + 6 merged movepools fixed) with a monthly
   refresh script. NOT done from Step 0: the Task Scheduler registration
   itself (`scripts/schedule-update-data.ps1` needs a human-run once —
   the automated session was not permitted to register a task).
   **Step 1 (fix31 one-liners) DONE 2026-08-26** — three worktree agents
   (branches step1/sim, step1/agent, step1/calc, merged by 5083d61), every
   item unit-checked + mutation-tested; sim-fidelity on main: envelope
   0.947 (was 0.938), all-known slice 0.956. **Step 2 (Phase 0) DONE
   2026-08-26** (branch step2/phase0, merged f017ebe): candidate-table
   log / DecisionReadout / schema 2, parallel worlds (measured 8 threads
   = ~58% of serial iterations, so `search_threads` ships as 1 — b3143f4),
   gate flags (docs/gates.md), RootContext/EvalScale, leaf lane removed
   (archive/leaf-lane), seed key + golden-replay tool. **fix31 =
   ab/bin/botFix31.exe (b3143f4, SHA256 F829BEC96E54)**. Gauntlet leg 1
   vs fix30: run-20260826-212338 26-34, extension run-20260827-005231
   27-33 — **pooled 53-67 (44.2%, two-sided p=0.24)**: under the
   pre-declared 45% line, so fix31 is NOT cleared for the ladder on its
   own (not significant either; endgame conditionals identical to fix30:
   2v1-ahead 82%/82%, 1v1 50%/50%). fix32 supersedes it — judge fix32's
   gauntlet; if that also reads negative, bisect fix31 (S1 world-local
   Choice lock first, then the M2/M3 calc chains, then the data refresh). **Step 3 (fix32) STARTED
   2026-08-26 as WIP**: three worktree agents on branches step3/state
   (S7/S10/S16-S18 tracking + root import), step3/evidence (S5/S6/S8/S9/
   S13/S14, M9 generator port, weighted worlds, sampler validation),
   step3/sim (S2 sub HP, volatiles, reactive abilities, loader flags/evs)
   — each branch's last "WIP step3/*:" commit message lists DONE vs LEFT.
   Worktrees C:\ProgramFolder\psb-step3-{state,evidence,sim} may still
   exist (`git worktree list`); resume by finishing each branch's LEFT
   list, merging (state -> sim -> evidence), then the fix32 gauntlet +
   paired run #1 vs fix30 per the master plan.
   **Step 3A (branch step3/state) DONE 2026-08-27**: BattleState tracks
   what the log exposes — S18 timers (Taunt/Encore/Yawn/tox/sleep/Salt
   Cure/recharge, screens/Tailwind/weather/terrain/Trick Room remaining
   turns), the stored Request + our PP ledger, root import of all of it;
   S16/S7/S17 (`SimMon::fullMoves`), protocol LOW items, S10 drag/cant
   records. Population rates re-measured (docs/profile-rates-2026-08-26.md,
   constants unchanged); mutation sets 1+2 (17 mutations) all caught.
   **Step 3B (branch
   step3/evidence) DONE 2026-08-27**: S5/S6/S8/S9/S13/S14 evidence fixes;
   `drawRoleMoves` is the generator's own moveset builder (teams.ts port,
   `gen::Builder`), `sampleHiddenTeam` carries randomTeam's constraints +
   family weights, per-role ability table `data/gen9_role_abilities.json`
   (tools/gen_sample.js), weighted worlds (`RootContext::worldWeight` ->
   the root's mix average; `worldWeights` / per-world `worldWeight` in the
   decision log); sampler validation (tools/sampler_check,
   docs/sampler-validation-2026-08-26.md): 8 of 147,200 drawn sets outside
   the generator's pair table (0.005%, one Raichu pair at the oracle's
   noise floor), zero M9 predicate violations, move-frequency deviation
   median 0.019 / p90 0.10 (team effects). Merge order state -> sim ->
   evidence; take step3/sim's `isSetupMoveId` at the merge.
   **Step 8 (measurement infrastructure) DONE 2026-08-27** on branch
   step8/measurement: `selfplay` (full-game driver, `selfplay-smoke`
   ctest), `turn-fidelity` (turn-model measurement: 91.6% of corpus turns
   reconstructible, 76.9% exact), `think-calibration` (2 s vs 6 s
   decision agreement), `tools/audit/sprt.py` + bootstrap CI in paired.py
   (`run-ab.ps1 -Sprt`, `paired-watcher.ps1 -Sprt`),
   `tools/ops/paired-run.ps1` (configs -> launch -> watch -> audit ->
   docs/paired-runs.md row), `tools/ml/candidate_table.py` +
   docs/learning-lanes.md (plumbing + pre-registered rules, no training).
   Numbers and verdicts: docs/measurement-2026-08-27.md.
   **Step 3C (branch `step3/sim`, WIP toward fix32) DONE 2026-08-27**: the
   simulator-volatiles + loader groups of Step 3 — Substitute HP pool
   (S2/M8), Heal Block / Throat Chop / Outrage lock+fatigue / partial
   trapping / Meteor Beam charge / Magic Bounce, S21 Imposter
   snapshot-restore + Baton Pass volatile set + hpUncertainty reset,
   contact/on-hit/absorb/Soul-Heart/Battle Bond/Harvest/Embody Aspect
   abilities + trapping in `legalActionsFor`, screen-breakers / Ice
   Spinner / Ceaseless Edge / Stone Axe / Encore override / Rage Fist /
   Endeavor / Counter / Mirror Coat / Beat Up / Tantrum / Lash Out /
   Fickle Beam, sim-enforced Choice/Encore/rampage/charge locks + MCTS
   `legalityKey`, `heldItem()` on Combatant, loader flags + per-role
   evs/ivs + role-aware `estimateRandbatsStats`. Eight commits, each unit-
   + mutation-tested; new SimMon/Combatant fields hashed in endgame.cpp;
   9/9 suites warning-free. Deliberate non-coverage in
   `docs/known-gaps.md`. Merge order per the master plan is state -> sim
   -> evidence, then the fix32 gauntlet + paired run vs fix30.
   **fix32 BUILT 2026-08-27 = ab/bin/botFix32.exe (67ff798, SHA256
   20D46AE0906A)**: fix31 + all of Step 3 (branches step3/state 4f2da80,
   step3/evidence 1a25993, step3/sim 67ff798) + Step 8 (e1cba18). Gauntlet
   leg 1 vs fix30 started (run-ab, 60 games); sim-fidelity re-run pending.
   Step 4 (quality, golden-pinned) and Step 5 (docs) started as worktree
   agents on branches step4/quality and step5/docs.
