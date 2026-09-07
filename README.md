# pokemon-showdown-bot

A C++20 bot that plays **Gen 9 Random Battles** on
[Pokémon Showdown](https://play.pokemonshowdown.com), talking directly to the
simulator's WebSocket protocol. It infers the opponent's hidden sets from what
the battle log reveals, samples possible worlds, and searches them with
Monte-Carlo tree search plus exact endgame solvers before every click.

## Features

- **Full protocol client** — login (registered or guest names), ladder search,
  challenges, several concurrent battles, automatic reconnect and re-login.
- **Live battle state** — every move, switch, damage tick, status, hazard and
  field effect from both sides, plus PP tracking and turn-counted effects.
- **Opponent modeling** — a port of the random-battle set generator gives the
  plausible sets for each species; reveals, damage observations and turn
  order narrow them down (an optional Bayesian belief state does this
  explicitly).
- **Search** — K sampled opponent worlds, decoupled-UCT MCTS with an
  imitation-learned policy prior, regret-matching at the root for an
  unexploitable mix, and exact solvers for the last few mons.
- **Damage calculator** that mirrors the simulator's arithmetic (rolls,
  modifiers, abilities, items, terastallization).
- **Offline tooling** — a local A/B harness against a real Showdown server,
  self-play, replay-fidelity checks and paired-ladder measurement scripts.

## How it works

1. Connects to `wss://sim3.psim.us/showdown/websocket` and logs in through the
   Showdown login API (guest names need no password).
2. Searches the `gen9randombattle` ladder (or sends / accepts challenges),
   keeping `concurrent_battles` games running.
3. Parses the [sim protocol](https://github.com/smogon/pokemon-showdown/blob/master/PROTOCOL.md)
   into a battle state and an opponent model.
4. The `mcts` agent samples opponent worlds, runs MCTS over an internal turn
   simulator, mixes the root policies and answers with a `/choose` command.
   Exact endgame solvers take over when few mons remain.

The per-turn decision pipeline is described in `docs/pipeline.md`.

## Project layout

```
├── CMakeLists.txt        # CMake + vcpkg; one static lib (bot_core) + executables
├── CMakePresets.json     # mingw-debug / mingw-release presets (MSYS2 UCRT64)
├── vcpkg.json            # dependencies: ixwebsocket, nlohmann-json
├── config/
│   └── config.example.json
├── src/
│   ├── main.cpp          # entry point
│   ├── net/              # WebSocket client, login, reconnect, send queue
│   ├── protocol/         # |line| parser -> Message{room, type, args}
│   ├── battle/           # battle state, battle manager, damage calc, opponent model, belief
│   ├── bot/agent/        # the decision pipeline and baseline agents
│   ├── bot/search/       # evaluation, turn simulator, MCTS, endgame solvers
│   ├── bot/eval/         # policy prior (imitation net), win-probability calibration
│   ├── data/             # game-data loader
│   └── util/             # config, id normalization, parallel helpers
├── data/                 # Pokédex, moves, items, abilities, random-battle sets, type chart
├── scripts/              # update-data.ps1 refreshes the game data (+ monthly scheduler)
├── tests/                # ctest suites
├── tools/                # offline tools: replay extraction, fidelity checks, self-play,
│                         #   audit / measurement scripts (see tools/README.md)
├── ab/                   # run-ab.ps1: local A/B harness against a vendored Showdown server
├── ml/                   # replay scraper and training-data pipeline
└── docs/                 # design docs, pipeline description, known gaps (docs/README.md)
```

## Prerequisites (Windows)

- [MSYS2](https://www.msys2.org/) with the UCRT64 toolchain:
  `pacman -S mingw-w64-ucrt-x86_64-gcc mingw-w64-ucrt-x86_64-cmake mingw-w64-ucrt-x86_64-ninja`
- [vcpkg](https://github.com/microsoft/vcpkg) cloned to `C:\vcpkg` and
  bootstrapped, with `VCPKG_ROOT=C:\vcpkg` set

`CMakePresets.json` hardcodes the compiler and ninja under
`C:/msys64/ucrt64/bin`; if MSYS2 lives elsewhere, edit those paths or pass
them on the configure line. `vcpkg.json` pins a `builtin-baseline`; if your
vcpkg checkout is older than that commit, `git -C $env:VCPKG_ROOT pull` first.

## Building

From PowerShell:

```powershell
cmake -S . -B build/release --preset mingw-release   # once; vcpkg builds the deps
cmake --build build/release -j 8
Set-Location build/release; ctest
```

The executables are statically linked, so they run without MSYS2 DLLs.
`showdown-bot --version` prints the git hash the binary was built from.

## Running

```powershell
.\build\release\showdown-bot.exe                     # uses config/config.json
.\build\release\showdown-bot.exe path\to\my.json      # positional config path
```

Each instance writes `decisions.jsonl` into its **working directory** and
watches for a `stop.grind` file there: create it and the bot finishes its
current battles and exits. Run each instance from its own directory.

## Configuration

```sh
cp config/config.example.json config/config.json
# edit config.json: at least the username
```

| key | default | meaning |
|---|---|---|
| `server_url` | `wss://sim3.psim.us/showdown/websocket` | Simulator WebSocket endpoint. |
| `login_url` | `https://play.pokemonshowdown.com/api/login` | Login API. |
| `username` / `password` | — / `""` | Showdown login. Empty password = play as an unregistered guest name. |
| `format` | `gen9randombattle` | Format to queue or challenge in. |
| `avatar` | `""` | Avatar to set after login. |
| `agent` | `mcts` | `mcts` (sampled worlds + MCTS + endgame solvers); `smart` = maximin search; `effective` = type-effectiveness only; `random`. |
| `search_depth` | `2` | Look-ahead in turns for the `smart` agent. |
| `search_time_ms` | `6000` | MCTS wall-clock budget per decision. |
| `sample_worlds` | `8` | Opponent-set samples per decision. |
| `search_iterations` | `0` | `> 0`: fixed iterations per world instead of a clock — decisions become a pure function of position + seed. |
| `search_threads` | `1` | Threads the sampled worlds run on; `0` = logical CPUs. |
| `seed` | `0` | `0` = random; otherwise reproducible runs. |
| `gate_*` | see `docs/gates.md` | On/off switches for individual heuristic stages and experimental features. |
| `data_dir` | `data` | Where the game-data JSONs live (`scripts/update-data.ps1` refreshes them). |
| `challenge_user` | `""` | If set, challenge this user instead of laddering. |
| `accept_from` | `[]` | If non-empty, only accept challenges from these users. |
| `max_battles` | `1` | Exit after this many finished battles. |
| `concurrent_battles` | `1` | Games kept running at once. |
| `ladder` | `true` | Search the ladder; `false` = idle and accept challenges. |
| `set_timer` | `true` | Send `/timer on` at battle start. |
| `log_protocol` | `false` | Print every raw protocol line. |
| `insecure_tls` | `false` | Disable TLS verification (last resort). |
| `local` | `false` | Local `--no-security` server: log in without an assertion. |
| `login_retry_max` / `login_retry_base_s` | `24` / `60` | Retries when the name is still in use after a disconnect; delay doubles per attempt (cap 600 s). |
| `reconnect_max` | `360` | Consecutive failed connects before exiting (`0` = forever); the socket retries every 1–10 s and re-logs-in on success. |

`config/config.json` is git-ignored so credentials are never committed.

## Tooling

- `ab/run-ab.ps1` — offline A/B of two binaries on a local Showdown server.
- `tools/audit/` — post-session reports, paired-run comparison, conditionals.
- `tools/ops/` — one-command paired ladder runs with a stop-loss watcher.
- `selfplay`, `golden-replay`, `turn-fidelity`, `sim-fidelity`, `sampler-check`,
  `think-calibration` — offline regression and measurement tools built by CMake.

See `tools/README.md` and `ml/README.md`.
