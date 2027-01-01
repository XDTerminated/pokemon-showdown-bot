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

## Results

- **Ladder:** rated 2081 after the last session (2026-12-31), with a peak of
  2131. The first 99 games after the December 2026 rewrite went 63-36 and took
  the rating from 1547 to 2039.
- **Against [Foul Play](https://github.com/pmariglia/foul-play)**, a strong
  open-source bot: 395-392 at equal thinking time (1 s a move), with an earlier
  build of this version.
- **Value network (tried, off by default):** a small PyTorch network trained on
  195,000 self-play games and run in plain C++ inside the search. It won 569-430
  against the default bot at equal search iterations, but 517-476 at equal time,
  because it slows the search down. That missed the 53.1% bar set beforehand, so
  the default bot does not use it. Trained weights are not included. Details in
  `docs/neural-net-plan.md`.

What each change was worth, including the ones that failed, is in `docs/gates.md`.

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
src/          the bot
  net/          WebSocket client, login, reconnect, send queue
  protocol/     |line| parser -> Message{room, type, args}
  battle/       battle state, battle manager, damage calc, opponent model, belief
  bot/agent/    the decision pipeline and baseline agents
  bot/search/   evaluation, turn simulator, MCTS, endgame solvers
  bot/eval/     policy prior (imitation net), win-probability calibration
  data/ util/   game-data loader, config, small helpers
tests/        ctest suites; tests/data is a frozen copy of the game data
data/         live game data (refresh with tools/data/update_data.py)
config/       config.example.json
docs/         decision pipeline, gate flags, known gaps
tools/        everything that is not the bot itself (tools/README.md)
  setup.sh      one-time setup
  ops/          A/B matches, paired ladder runs, frozen builds
  audit/        session reports, statistics
  data/         game-data refresh, replay scraper
  ml/           training and calibration scripts
  cpp/ js/      C++ and node measurement tools

git-ignored:  build/  .venv/  local/ (server clone, frozen binaries, runs, replays)
```

## Setup (macOS / Linux)

Needs a C++20 compiler (`xcode-select --install`), python3, git and node.
Nothing is installed outside the project folder.

```sh
tools/setup.sh                              # tools, build, local server
export PATH="$PWD/.venv/bin:$PATH"          # cmake + ninja for this shell

cmake --build --preset release              # rebuild after a change
ctest --preset release                      # all suites, ~10 s
```

On Windows the original MSYS2 + vcpkg route still works through the
`mingw-release` preset (compiler paths are in `CMakePresets.json`).

## Running

```sh
cp config/config.example.json config/config.json   # set at least the username
build/release/showdown-bot                          # uses config/config.json
build/release/showdown-bot path/to/my.json
```

Each instance writes `decisions.jsonl` into its **working directory** and
watches for a `stop.grind` file there: create it and the bot finishes its
current battles and exits. Run each instance from its own directory.

## Measuring a change

```sh
tools/ops/build_version.py HEAD --name before        # freeze a build in local/bin/
tools/ops/run_ab.py build/release/showdown-bot local/bin/before --games 200
```

`run_ab.py` plays on a private server on this machine. `paired_run.py` compares
two builds on the real ladder and swaps the accounts halfway.

## Configuration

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
| `sample_worlds` | `16` | Opponent-set samples per decision. |
| `search_iterations` | `0` | `> 0`: fixed iterations per world instead of a clock — decisions become a pure function of position + seed. |
| `search_threads` | `1` | Threads the sampled worlds run on; `0` = logical CPUs. |
| `seed` | `0` | `0` = random; otherwise reproducible runs. |
| `gate_*` | see `docs/gates.md` | On/off switches for individual heuristic stages and experimental features. |
| `data_dir` | `data` | Where the game-data JSONs live (`tools/data/update_data.py` refreshes them). |
| `challenge_user` | `""` | If set, challenge this user instead of laddering. |
| `accept_from` | `[]` | Only accept challenges from these users. With `ladder` on they get one extra game beside the ladder ones (not counted in `max_battles`), and `[]` accepts nobody; with it off, `[]` accepts everyone. |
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

See `tools/README.md` for the rest of the tooling.
