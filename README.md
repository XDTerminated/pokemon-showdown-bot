# pokemon-showdown-bot

A C++20 bot that plays Gen 9 Random Battles on [Pokémon Showdown](https://play.pokemonshowdown.com) by connecting directly to the simulator's WebSocket protocol.

## How it works (high level)

1. Connects to `wss://sim3.psim.us/showdown/websocket`.
2. Logs in via the Showdown login API (HTTPS POST → assertion token).
3. Searches for a `gen9randombattle` ladder match.
4. Parses the [Showdown sim protocol](https://github.com/smogon/pokemon-showdown/blob/master/PROTOCOL.md) — every move, switch, damage tick, and status change from both sides — into a live battle state.
5. A decision engine picks a move/switch each turn and sends it back as a `/choose` command.

## Project layout

```
├── CMakeLists.txt        # Build definition (CMake + vcpkg)
├── CMakePresets.json     # Configure/build presets for MinGW-w64
├── vcpkg.json            # Dependency manifest (websocket, JSON)
├── config/
│   └── config.example.json  # Copy to config.json and fill in credentials (git-ignored)
├── src/
│   ├── main.cpp          # Entry point: wiring, main loop
│   ├── net/              # WebSocket client, login/auth HTTP calls
│   ├── protocol/         # Showdown message tokenizer + typed event structs
│   ├── battle/           # Battle manager, request parsing, observed-state tracking
│   ├── bot/              # Agents: random baseline + type-effectiveness v1
│   ├── data/             # Dex: loads/indexes the game data below
│   └── util/             # Config loading, id normalization
├── data/                 # Pokedex, moves, items, abilities, randbats sets, type chart
├── scripts/              # update-data.ps1 refreshes the downloaded data files
├── tests/                # ctest suites: dex-test, battle-state-test
└── docs/                 # Design notes, protocol references
```

## Prerequisites

- [MSYS2](https://www.msys2.org/) with the UCRT64 toolchain: `pacman -S mingw-w64-ucrt-x86_64-gcc mingw-w64-ucrt-x86_64-cmake mingw-w64-ucrt-x86_64-ninja`
- [vcpkg](https://github.com/microsoft/vcpkg) cloned to `C:\vcpkg` and bootstrapped, with `VCPKG_ROOT=C:\vcpkg` set

The CMake presets point at `C:/msys64/ucrt64/bin` directly, so only vcpkg needs to be on `PATH`/`VCPKG_ROOT`.

## Building

From PowerShell:

```powershell
$env:PATH = "C:\msys64\ucrt64\bin;$env:PATH"
cmake --preset mingw-debug
cmake --build --preset mingw-debug
```

The first configure builds ixwebsocket + mbedTLS + zlib via vcpkg (a few minutes); after that it's incremental. The binary lands in `build/debug/showdown-bot.exe` and is statically linked — no extra DLLs needed to run it.

## Running

```powershell
.\build\debug\showdown-bot.exe            # uses config/config.json
.\build\debug\showdown-bot.exe path\to\other-config.json
```

It connects, logs in, and currently prints every protocol message the server sends (battles come next).

## Configuration

```sh
cp config/config.example.json config/config.json
# edit config.json with your Showdown username/password
```

`config/config.json` is git-ignored so credentials never get committed.

Options:

| key | default | meaning |
|---|---|---|
| `username` / `password` | — | Showdown login. Empty password = play as an unregistered name. |
| `format` | `gen9randombattle` | Format to queue/challenge in. |
| `agent` | `smart` | `smart` = maximin search + researched heuristics (see docs/strategy.md); `effective` = type-effectiveness only; `random` = random legal moves. |
| `search_depth` | `2` | Simulated turns the smart agent looks ahead (3 ≈ 100 ms/decision). |
| `data_dir` | `data` | Where the game-data JSONs live (see `scripts/update-data.ps1`). |
| `max_battles` | `1` | Exit after this many finished battles. |
| `ladder` | `true` | Search the ladder. `false` = idle and accept incoming challenges (one at a time). |
| `challenge_user` | `""` | If set, (re-)challenge this user until `max_battles` is reached (requires a registered account to send challenges). |
| `avatar` | `""` | Avatar to set after login. |
| `log_protocol` | `false` | Print every raw protocol line (noisy; great for debugging). |
| `insecure_tls` | `false` | Disable TLS verification (last resort). |
