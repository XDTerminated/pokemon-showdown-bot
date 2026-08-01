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
│   ├── battle/           # Battle state tracking (our team, opponent info, field)
│   ├── bot/              # Decision engine (starts random-legal, gets smarter later)
│   └── util/             # Logging, config loading, helpers
├── data/                 # Cached game data (pokedex/moves JSON) if needed
├── tests/                # Unit tests (protocol parsing is very testable)
└── docs/                 # Design notes, protocol references
```

## Prerequisites

- MinGW-w64 (GCC 12+) — e.g. via [MSYS2](https://www.msys2.org/) or [WinLibs](https://winlibs.com/)
- CMake 3.21+ and Ninja
- [vcpkg](https://github.com/microsoft/vcpkg), with the `VCPKG_ROOT` environment variable set

## Building

```sh
cmake --preset mingw-debug
cmake --build --preset mingw-debug
```

The binary lands in `build/debug/showdown-bot.exe`.

## Configuration

```sh
cp config/config.example.json config/config.json
# edit config.json with your Showdown username/password
```

`config/config.json` is git-ignored so credentials never get committed.
