# pokemon-showdown-bot

C++20 bot that plays **gen9randombattle** on the rated Pokémon Showdown ladder
(wss://sim3.psim.us). Main account `ExistingBalance376`, challenger/paired
account `ExistingBalance377` — both UNREGISTERED guest names (empty password);
don't advertise them. Goal: break 1400/1500 Elo; measured ~1330-1440 implied
strength depending on the week (that spread is the environment, not the bot).
Full record: `docs/history.md`. Doc index: `docs/README.md`.

## Build & test (hard rules)

- **Build with the PowerShell tool, never the Git Bash tool** — msys2 g++
  silently produces nothing under Git Bash. CMake + Ninja, MinGW (msys2
  ucrt64), static: `cmake --build build/release -j 8` (configure once:
  `cmake -S . -B build/release --preset mingw-release`).
- Tests: `cd build/release; ctest` — 10 suites (dex, battle-state, calc,
  search, agent, mcts, policy-prior, request, send-queue, selfplay-smoke),
  sharing `tests/check.h` + `tests/fixtures.h`. All green AND a warning-free
  build (`-Wall -Wextra -Wshadow`; `-DBOT_WERROR=ON` enforces it) is the bar
  for any commit. Decision-logic fixes are **mutation-tested**: invert the
  change, confirm named checks fail, restore byte-exact.
- LF everywhere (`.gitattributes`, `.editorconfig`); style `.clang-format`
  (Google, 100 cols, 4-space) via the pip `clang-format` package — run it on
  touched C++ files. The Bash tool mangles backslash escapes in heredocs —
  use script files or the Edit tool.
- History was rewritten 2026-09-07 (JSONL purged for GitHub): hashes cited
  below and in docs/ are PRE-rewrite ids — `docs/commit-map.md` maps them;
  binaries built before that date report the old hash.
- `showdown-bot --version` prints the git hash the binary was built from;
  record THAT in the lineage, never a hand-copied prefix.
- Game data: `scripts/update-data.ps1` (sets.json + pkmn item lists via
  `scripts/merge_randbats.py`); the bot warns when sets are >45 days old;
  `scripts/schedule-update-data.ps1` registers the monthly refresh (needs one
  human run).
- Commits: no Claude co-author trailers; write the message to a file and
  `git commit -F` (PowerShell here-strings mangle multiline `-m`).

## Architecture

Everything under `src/` is ONE static library `bot_core`; tests and tools
link it; `showdown-bot` adds `main.cpp`, `battle_manager` and the network
layer.

```
src/net/        websocket client, login (guest assertion, |nametaken| retry), send queue
src/protocol/   |line| parser -> Message{room,type,args}
src/battle/     battle_state (their side + timers + our PP ledger), battle_manager,
                calc (mirrors the sim's 4096 chains), opponent_model (roles,
                gen::Builder generator port, world sampling), request (|request| JSON)
src/bot/agent/  smart_agent.cpp choose() pipeline + buildRootSim + readout();
                gates.h (gate_* switches); smart_agent_threat/switch/worlds.cpp
src/bot/search/ search.cpp (eval, EvalScale, RootContext, maximin), search_sim.cpp
                (the turn simulator: one runTurn for EV/sampled/forced), mcts
                (DUCT + RM+ root, legalityKey), endgame (exact solvers)
src/bot/eval/   policy_prior + policy_net.h (47-feature imitation prior),
                policy_features (shared train/serve featurizer), win_prob
src/bot/        decision_log (decisions.jsonl schema 2), decision_readout.h (Stage ids)
src/data/       dex loader (data/*.json incl. gen9_role_abilities.json)
src/util/       config, ids, parallel.h
tools/          C++: replay_extract, sim_fidelity, policy_featurize, golden_replay,
                sampler_check, selfplay, turn_fidelity, think_calibration;
                gen_sample.js (generator oracle); audit/ (session.py, audit.py,
                paired.py, sprt.py, conditionals.py, profile_rates.py);
                ml/ (train_policy, export_policy_net, calibrate_winprob,
                candidate_table); ops/ (paired-run/launch/watcher.ps1) — tools/README.md
ab/             run-ab.ps1 pool A/B harness + vendored server + bin/ (lineage binaries)
ml/             replay corpus (5000 games ≥1500) + scraper; tests/ the 10 suites
```

## The per-turn pipeline (`docs/pipeline.md` has the full text)

Earlier stages preempt later ones; each writes a `Stage` id + `reason`.
1. Forced situations (wait / preview / recharge / forced switch / trapped).
2. Guaranteed-KO shortcut — provable over their items AND abilities, ~12
   vetoes (Sub, sleep, Ditto, unspent tera, heal-through, 15% headroom when
   slower); never proposes tera. `gate_gko` — OFF by default since fix36
   (measured null, docs/gates.md ledger); the search prices the KO row.
3. Priority finisher — slower, about to be KO'd, priority beats their lethal
   priority; Sucker Punch excluded. `gate_priority_finisher`.
4. Switch stages — root switch veto, scored sack (2-sack cap), revenge, wall
   hold, forced-switch ranking; finish rule / discipline under 15% — both
   OFF by default since fix36 (`gate_finish_rule`, `gate_finish_discipline`;
   measured null / negative, docs/gates.md ledger).
5. Stochastic solver (≤3 living, nothing hidden): chance ENUMERATED via
   `simulateTurnForced`; honest win probabilities; preempts even when losing.
6. Chance-free ≤2v2 solver: exact 0/1 only on diceless lines (honours
   `hpUncertainty`); preempts only with a sheet ≥ 0.5.
7. MCTS-DUCT over K=8 sampled worlds (6 s split per world, `search_threads`
   default 1 — 8 threads gave ~58% of serial iterations), depth 12, open-loop,
   PUCT c=1.25 with the imitation prior; root aggregates POLICIES: per-world
   RM+ mix, likelihood-weighted average, 0.10 floor, collapse at census > 80.
8. Emission: anti-churn (repeat switch needs ΔP(win) > 0.04), withdraw block,
   tera discipline chain (P(win) gate at 0.10), pwin + candidate table logged.

## Invariants (do not regress)

- `simulateTurn(.., rng)`: `rng == nullptr` = EV mode (chance smeared /
  gated at 0.5 — maximin, threat helpers); non-null = sampled (MCTS,
  selfplay); `simulateTurnForced` = dice pre-decided (solver, turn-fidelity).
  One `runTurn()` serves all three.
- **EV mode lies about coin flips.** Anything claiming exact 0/1 must prove
  the line diceless or enumerate the dice (fix10/fix12 lesson; the
  chance-free gate's `hpUncertainty` is the cross-turn form).
- ONE "setup move" definition: `search::isSetupMoveId`. Item evidence is the
  ORIGINAL item; `role.items` IS complete — never re-port the generator's
  item rules. A knocked-off item never acts (`heldItem()`).
- The root import (`buildRootSim`) is the only place BattleState + Request
  become a SimState; new tracked state must be imported there and hashed in
  `hashSide` (endgame.cpp) — every SimMon field is a memo key.
- **No shipping on noise**: pre-register the decision rule, report either
  way, retract artifacts publicly. Closed lanes stay closed without NEW
  evidence (below).

## Validation (hard-won)

- **Pool gauntlet** `ab/run-ab.ps1 -BinaryA .. -BinaryB .. -Games 60
  -Concurrent 3 [-Sprt]`: 2 legs vs recent champions; losing a leg (pooled
  < 45%) blocks the ladder. 60 games resolve ~±12%; small-fraction features
  need a conditional (`tools/audit/conditionals.py pool`). A 2 s think-time
  leg is a valid regression gate for non-search changes (95% agreement vs a
  67.5% reseed floor — docs/measurement-2026-08-27.md); keep 6 s for search
  changes and the last leg before a ladder run. A flat pool result is not
  disqualifying for an exploitability-shaped change (fix28: even in pool,
  +57 on ladder).
- **Ladder sessions carry a ±50-60 Elo environment term**; NEVER compare
  builds across sessions. **Paired runs** are the judge: two accounts, same
  window, `concurrent_battles: 2` each, ~400/side, band-matched, both
  binaries fix22+ (search retry). `tools/ops/paired-run.ps1` runs one end to
  end and appends a row to `docs/paired-runs.md`; `paired.py` prints z/p and
  a bootstrap 95% CI; `sprt.py` (H0 0.5 vs H1 0.55, α=β=0.05) stops a run
  only on OPPOSITE verdicts on the two sides. p > 0.05 does not ship.
- **Stop-losses**: watchers create `stop.grind` in the bot's cwd at WR < 0.40
  after 120 games; the bot drains and exits. Never run a ladder grind and a
  pool A/B at once (shared CPU cost ~150 Elo). Disable machine sleep
  overnight; hung bots after wake need killing.
- `selfplay` (1000 games in ~45 min at reduced budgets) is a regression gate
  for search/eval/sim changes, blind to exploitability and to the sim's own
  gaps; `turn-fidelity` and `sim-fidelity` are the model/calc regression
  numbers; `golden-replay` dumps must match for behaviour-preserving
  refactors.

## Closed by measurement

Compute scaling (think-time and worlds; adaptive time), static
position→P(win) eval (3x), leaf distillation (4x; removed to branch
`archive/leaf-lane` 5083d6134a3e553637a09e223ce6d1e634deaa42), policy-net
retraining on more data (−46 Elo), the randbats item-rule port. Verdicts in
auto-memory (`~/.claude/projects/c--ProgramFolder-pokemon-showdown-bot/memory/`)
and `docs/history.md` "Closed by measurement" — read before proposing
eval/compute/prior work; the reopening bars are written there.

## Operations

- **Grind config** (positional arg, NOT --config; one working directory per
  instance — `decisions.jsonl` and `stop.grind` live in cwd):
  `{"username": "...", "password": "", "format": "gen9randombattle",
  "agent": "mcts", "search_time_ms": 6000, "sample_worlds": 8, "max_battles":
  400, "ladder": true, "concurrent_battles": 2, "data_dir":
  "C:/ProgramFolder/pokemon-showdown-bot/data", "set_timer": true}`.
  Optional: `"seed"` (0 = random; with `"search_iterations": N` > 0 every
  decision is a pure function of position + seed), `"search_threads"` (1;
  0 = logical CPUs), `"gate_*"` (defaults per docs/gates.md's flag table —
  since fix36 `gate_gko` / `gate_finish_rule` / `gate_finish_discipline`
  default false; `true` on all three = the fix35 bot), `login_retry_*`,
  `"reconnect_max"` (360 consecutive failed connects ≈ 1 h; 0 = forever).
- Ratings come from replay `|player|` lines (the rating API 404s for these
  accounts). Post-session report: `python tools/audit/audit.py --log <out>
  --cache <dir> --bot <account> [--decisions <that instance's file>]`.
- decisions.jsonl (schema 2): state, `stage`, `reason`, `v`/`d` (null on
  shortcut rows), `pwin`, `mixedPick`, and for search rows the `candidates`
  table with per-world `{visits, avgScore, mixProb, worldWeight}`,
  `worldSeeds`, `worldIterations`, `worldWeights`, `vetoedSwitches`, `chosen`.
- Where the raw data lives (archive JSONL, the 2026-08 session scratchpad,
  `ab\logs\run-<stamp>\`, `ab\bin\`): docs/history.md "Where the raw data
  lives". **champion.exe = botFix32.exe** (SHA-256 prefix 20D46AE0906A; fix30 5C3BDFD6372D before 2026-08-28).

## Current state (2026-08-28) — the ONE open item

**The queued measurements for fix33/fix34 and the Step 7 gates.** fix32 is
CHAMPION as of 2026-08-28: paired run #1 fix32 (A/376) vs fix30 (B/377),
five fragments in C:/ProgramFolder/psb-paired/run1 (out1-out5), pooled
**+94 Elo, sd 25, z=+3.78, p=0.0002, 95% CI [+45, +143]** over 387/411
clipped games (per fragment -24 / +140 / +171 / +225 / +194); endgame
conditionals within noise (2v1-ahead 65% vs 66%, 1v1 30% vs 35%); implied
strength 1540-1579 on the main account in fragments 2-5 — the 1500 goal met
on the live ladder as a paired verdict (docs/paired-runs.md). Gauntlet had
passed 31-29 vs fix30 and 32-28 vs fix28; sim-fidelity envelope 0.962.
**champion.exe = botFix32.exe (git 67ff798, SHA-256 prefix 20D46AE0906A).**
Two gaps surfaced by the run, both round-2 items: the client does not
reconnect after a DNS/connect error (only |nametaken| has retry logic —
both bots sat idle 45 min on 2026-08-28), and the exact endgame solvers
are skipped whenever an opponent mon is hidden, so 2v2-with-one-hidden
decisions fall to MCTS in its saturated regime (game 2672032604: a 69%
Toxapex switched into a +2 Hydrapple instead of Shadow Ball first).

Step 4 (code-quality pass) is DONE and merged: **fix33 = ab/bin/botFix33.exe
(git 8358fc5, SHA-256 prefix BFCF00832F9C)**, 18 golden-identical commits,
12 suites; its gauntlet vs fix32 read 27-33 (45.0%, p=0.52, run-20260829-172640;
endgame conditionals ahead) — even within noise, accepted 2026-08-29. Left for later by design: choose() into stage objects (after Step 7's
gate experiments), the P3 damage oracle (the agent mirrors differ in accuracy
model + pessimistic-set loops — needs a measured change), maximin rng band,
Q12 id normalization. Step 5 (docs) DONE. Step 6 (POD state) DONE and
merged: **fix34 = ab/bin/botFix34.exe (git eb2b6b3, SHA-256 prefix
373CA9734420)**, 8 golden-identical commits, SimState trivially copyable,
~3.5x iterations/decision (not the 5-20x guess: memo hits, per-node maps and
the prior's string features now dominate); gauntlet vs fix33 27-33 (45.0%,
p=0.52, run-20260829-182008) — even within noise, accepted 2026-08-29. Both
golden-identical refactors read 27-33 on the A seat, so an A/A control leg
(fix35 vs fix35) was run before the gate legs: 32-28 for seat A (p=0.28,
run-20260829-191455) — no seat bias; the 27-33s were noise. Step 7a (belief state, offline
half) DONE: item NLL -8% / role -3% / ability -2% vs the uniform sampler
(docs/belief-state-2026-08-27.md) — under the 10% lane bar, so the live half
is a paired-run EXPERIMENT. Step 7 code DONE and merged (bb000ec), all
behind config gates defaulting OFF (docs/gates.md): `gate_belief` (live
BeliefTracker in BattleState, worldSets logged; belief-flip 3.2% overall /
11% on evidence decisions), `gate_tree_replacement` (faint replacement +
pivot target as forced-choice tree nodes / solver enumeration),
`gate_shared_tree` (one information-set MCTS tree over the K worlds,
root-parallel replicas: T=4 banks ~2.7x iterations), `gate_interior_rm`.
Golden pins per flag in docs/golden-pins/. Round-2 fixes merged 2026-08-29:
reconnect + re-login after connect/DNS errors (dead rooms abandoned after a
20 s grace so searches refill; config `reconnect_max`), and `gate_solver_hidden`
(stochastic solver per sampled world when a mon is hidden; 2v2 at depth 4;
regression = game 2672032604 t22; its flag-ON pool leg LOST 21-39 with endgame conversions collapsing — rejected as built, stays off, docs/gates.md ledger) — **fix35 = ab/bin/botFix35.exe (git
43261c8, SHA-256 prefix 1EF82A831F57)**, decisions golden-identical to fix34
with every gate off. Gate legs 2026-09-05/06 (docs/gates.md ledger): gKO off
30-30, finish rules off 27-33, anti-churn off 31-29 (kept on its conditional);
solver_hidden ON lost 21-39, shared_tree ON lost 16-44, interior_rm ON lost
25-35 (all three rejected, stay off); belief ON 32-28 and tree_replacement ON
34-26 pass to paired runs. Combined gKO+finish-rules-off 34-26 → **fix36 =
ab/bin/botFix36.exe (git d761949, SHA-256 prefix FEDEA0B58BA3)**: those three
gates default OFF; gauntlet vs fix32 then paired #2 = fix36+gate_belief (A)
vs fix32 (B). Queued measurements (pool legs via
`ab/run-ab.ps1 -ExtraConfigA`, then paired #2/#3): gauntlets fix33 vs fix32
and fix34 vs fix33 (must read even), the pre-registered gate-off legs (gKO
first), fix34+each new flag vs fix34. Remaining Step 7 text (gate
off-experiments, belief state, shared tree — each its own paired run).
Everything RESOLVED before today is in `docs/history.md`; the plan is
`docs/master-plan-2026-08-26.md`; what the model does not do is
`docs/known-gaps.md`.
