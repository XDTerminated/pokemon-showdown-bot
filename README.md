# pokemon-showdown-bot

A C++20 bot that plays Gen 9 Random Battles on [Pokémon Showdown](https://play.pokemonshowdown.com) by connecting directly to the simulator's WebSocket protocol. The rules and current state live in `CLAUDE.md`; the per-turn decision pipeline is `docs/pipeline.md`, the project history `docs/history.md`, and `docs/README.md` indexes the rest. This file covers building, running and configuring.

## How it works (high level)

1. Connects to `wss://sim3.psim.us/showdown/websocket`.
2. Logs in via the Showdown login API (HTTPS POST → assertion token; guest names need no password).
3. Searches the `gen9randombattle` ladder (or challenges / accepts challenges), keeping `concurrent_battles` games running.
4. Parses the [Showdown sim protocol](https://github.com/smogon/pokemon-showdown/blob/master/PROTOCOL.md) — every move, switch, damage tick and status change from both sides — into a live battle state and an inferred opponent model (randbats set inference, PP tracking, live tendency profile).
5. The `mcts` agent (default) samples opponent worlds, runs MCTS-DUCT over the internal turn simulator, solves the root into an equilibrium mix and sends the pick back as a `/choose` command. Exact endgame solvers preempt it when few mons remain.

## Project layout

```
├── CMakeLists.txt        # Build definition (CMake + vcpkg); one static lib bot_core + exes
├── CMakePresets.json     # mingw-debug / mingw-release presets (assume C:/msys64/ucrt64)
├── vcpkg.json            # Dependency manifest (ixwebsocket, nlohmann-json), pinned baseline
├── config/
│   └── config.example.json  # Copy to config.json and edit (config.json is git-ignored)
├── src/
│   ├── main.cpp          # Entry point: wiring, main loop
│   ├── net/              # WebSocket client, login (guest assertion, |nametaken| retry), send queue
│   ├── protocol/         # |line| parser -> Message{room,type,args}
│   ├── battle/           # battle_state (observed), battle_manager, calc, opponent_model, request
│   ├── bot/agent/        # smart_agent (the choose() pipeline), effective/random baselines
│   ├── bot/search/       # search (eval, maximin), search_sim (turn simulator), mcts, endgame
│   ├── bot/eval/         # policy_prior (imitation net) + shared featurizer, win_prob calibration
│   ├── data/             # Dex: loads/indexes the game data below
│   └── util/             # Config loading, id normalization, parallelFor
├── data/                 # Pokedex, moves, items, abilities, randbats sets, role abilities, type chart
├── scripts/              # update-data.ps1 refreshes the downloaded data files (+ monthly scheduler)
├── tests/                # 10 ctest suites (dex, battle-state, calc, search, agent, mcts,
│                         #   policy-prior, request, send-queue, selfplay-smoke); check.h +
│                         #   fixtures.h are shared plumbing
├── tools/                # C++: replay_extract / sim_fidelity / policy_featurize / golden_replay /
│                         #   sampler_check / selfplay / turn_fidelity / think_calibration;
│                         #   gen_sample.js; audit/, ml/, ops/ (see tools/README.md)
├── ab/                   # run-ab.ps1 local A/B harness (+ git-ignored server clone, logs, bin/)
├── ml/                   # replay scraper + imitation-row corpus
└── docs/                 # pipeline.md, known-gaps.md, history.md, the plan and audits;
                          #   docs/README.md is the index; docs/archive/ is historical
```

Repo size note: the measurement provenance (`decisions.jsonl`, 94 MB of
every ladder decision of the main account, and `ml/imitation_rows*.jsonl`,
82 / 94 / 233 MB) was untracked on 2026-08-26 (master plan Step 0). It lives
in the git-ignored `archive/` directory (`archive/decisions-sessions22-37.jsonl`,
`archive/ml/imitation_rows*.jsonl`) and in git history before that commit.

## Prerequisites

- [MSYS2](https://www.msys2.org/) with the UCRT64 toolchain: `pacman -S mingw-w64-ucrt-x86_64-gcc mingw-w64-ucrt-x86_64-cmake mingw-w64-ucrt-x86_64-ninja`
- [vcpkg](https://github.com/microsoft/vcpkg) cloned to `C:\vcpkg` and bootstrapped, with `VCPKG_ROOT=C:\vcpkg` set

`CMakePresets.json` hardcodes the compiler and ninja under `C:/msys64/ucrt64/bin`
(JSON allows no comments, so this is the note): install MSYS2 elsewhere and you
must edit those three `CMAKE_*` paths or pass them on the configure line.
`vcpkg.json` pins a `builtin-baseline`; if your vcpkg checkout is older than
that commit, `git -C $env:VCPKG_ROOT pull` first.

## Building

From PowerShell:

```powershell
cmake -S . -B build/release --preset mingw-release   # once; vcpkg builds deps (minutes)
cmake --build build/release -j 8
Set-Location build/release; ctest                    # 10 suites; data/ path is passed explicitly
```

The exes are statically linked (`-static`): no MSYS2 DLLs needed to run them.
`mingw-debug` is the same with `build/debug`.

## Running

```powershell
.\build\release\showdown-bot.exe                  # uses config/config.json
.\build\release\showdown-bot.exe path\to\grind.json  # positional config path (NOT --config)
```

Each bot instance writes `decisions.jsonl` into, and watches for a `stop.grind`
file in, its **working directory** — run each instance from its own directory.
Creating `stop.grind` makes the bot finish its current battles and exit.

## Configuration

```sh
cp config/config.example.json config/config.json
# edit config.json: username at minimum
```

All keys (defaults from `src/util/config.h`):

| key | default | meaning |
|---|---|---|
| `server_url` | `wss://sim3.psim.us/showdown/websocket` | Simulator WebSocket endpoint. |
| `login_url` | `https://play.pokemonshowdown.com/api/login` | Login API. |
| `username` / `password` | — / `""` | Showdown login. Empty password = play as an unregistered guest name. |
| `format` | `gen9randombattle` | Format to queue/challenge in. |
| `avatar` | `""` | Avatar to set after login. |
| `agent` | `mcts` | `mcts` (sampled worlds + MCTS + endgame solvers); `smart` = maximin search; `effective` = type-effectiveness only; `random`. |
| `search_depth` | `2` | Simulated turns the `smart` (maximin) agent looks ahead. |
| `search_time_ms` | `6000` | MCTS wall-clock budget per decision. |
| `sample_worlds` | `8` | Opponent-set samples per decision (MCTS). |
| `search_iterations` | `0` | `> 0`: every MCTS world runs exactly this many iterations and the endgame solvers get no wall clock — decisions become a pure function of position + seed (golden replays). `0` = `search_time_ms`. |
| `search_threads` | `1` | Threads the K sampled worlds (MCTS + endgame solvers) run on per decision; `0` = logical CPUs. Each world keeps its per-world budget, so wall clock per decision drops ~K-fold, but 8 threads measured only ~58% of the serial iteration count (contention) — serial is the shipped default until a pre-registered pool leg says otherwise. The root table is bit-identical to a serial run under the same seed. |
| `gate_priority_finisher`, `gate_root_switch_veto`, `gate_scored_sack`, `gate_anti_churn`, `gate_tera_rewrite`, `gate_withdraw_block` | `true` | On/off switches for the heuristic stages that pre-empt or rewrite the search; see `docs/gates.md` for what each does when off and the pre-registered experiments. |
| `gate_gko`, `gate_finish_rule`, `gate_finish_discipline` | `false` | The guaranteed-KO shortcut and the two finish rules, retired by fix36 (measured null / negative in the `docs/gates.md` results ledger); `true` re-enables the fix35 behaviour. |
| `gate_belief`, `gate_tree_replacement`, `gate_shared_tree`, `gate_interior_rm`, `gate_solver_hidden` | `false` | Step 7 / round-2 experimental features (`docs/gates.md`); `true` turns one on. |
| `seed` | `0` | `0` = random. Otherwise every per-room agent derives its RNG from it (world sampling, per-world search seeds, root picks): reproducible runs. |
| `data_dir` | `data` | Where the game-data JSONs live (see `scripts/update-data.ps1`). |
| `challenge_user` | `""` | If set, (re-)challenge this user instead of laddering. |
| `accept_from` | `[]` | If non-empty, only accept challenges from these users. |
| `max_battles` | `1` | Exit after this many finished battles. |
| `concurrent_battles` | `1` | Ladder games kept running at once (the per-IP limit is ~12 battle starts per 3 min). |
| `ladder` | `true` | Search the ladder. `false` = idle and accept incoming challenges. |
| `set_timer` | `true` | Send `/timer on` at battle start (turn off for friendlies). |
| `log_protocol` | `false` | Print every raw protocol line (noisy; great for debugging). |
| `insecure_tls` | `false` | Disable TLS verification (last resort). |
| `local` | `false` | Local `--no-security` server: log in without an assertion (what `ab/run-ab.ps1` uses). |
| `login_retry_max` | `24` | Retries on `\|nametaken\|` before giving up (`0` = exit on the first). Registered/banned/locked rejections always exit. |
| `login_retry_base_s` | `60` | First retry delay in seconds; doubles per attempt, capped at 600 s. |
| `reconnect_max` | `360` | Consecutive failed connects (DNS down, refused) before exiting; the socket retries every 1–10 s, so 360 ≈ 1 h of outage. `0` = retry forever. Every reconnect re-runs the login handshake and resumes the search; battles live at the drop are re-joined or abandoned after 20 s. |

`config/config.json` is git-ignored so credentials never get committed.

## Tooling

- `ab/run-ab.ps1` — offline A/B of two binaries against a local Showdown server (`-Sprt` for the sequential stop).
- `tools/audit/` — post-session report, paired-run comparison with bootstrap CI, SPRT, conditionals.
- `tools/ops/` — `paired-run.ps1` (a whole paired ladder run in one command), launcher, stop-loss watcher.
- `tools/ml/`, `ml/` — policy-net / calibration / candidate-table pipelines and the replay scraper.
- `golden-replay`, `selfplay`, `turn-fidelity`, `sim-fidelity`, `think-calibration`, `sampler-check` — the offline regression and measurement tools (built by CMake).

See `tools/README.md` and `ml/README.md`.
