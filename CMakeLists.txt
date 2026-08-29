cmake_minimum_required(VERSION 3.21)
project(pokemon-showdown-bot VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# "Warning-free" is the commit bar (CLAUDE.md); -DBOT_WERROR=ON makes the
# compiler enforce it. Opt-in so a new compiler version cannot break the
# build of a frozen lineage binary.
option(BOT_WERROR "Treat warnings as errors" OFF)
# Benchmark instrumentation (MCTS_ITER_LOG / CALC_PROFILE / CALC_MEMO_OFF
# environment switches) compiles in only with -DBOT_BENCH=ON: production
# binaries never consult the environment inside the search.
option(BOT_BENCH "Compile the getenv-driven benchmark instrumentation" OFF)

find_package(ixwebsocket CONFIG REQUIRED)
find_package(nlohmann_json CONFIG REQUIRED)

if(MINGW)
    # mbedtls/ixwebsocket need these Win32 libs (sockets, cert store,
    # BCryptGenRandom). Appended via STANDARD_LIBRARIES so they land at the
    # END of the single-pass link line.
    set(CMAKE_CXX_STANDARD_LIBRARIES
        "${CMAKE_CXX_STANDARD_LIBRARIES} -lws2_32 -lcrypt32 -lbcrypt")
    # Statically link the GCC runtime into every target so the exes run
    # without MSYS2 DLLs (ab/bin/ copies, plain cmd, the local A/B server).
    add_link_options(-static)
endif()

# Everything the bot is, minus main() and the network layer: what the tests
# and offline tools link against. One list, one compile per TU.
add_library(bot_core STATIC
    src/battle/battle_state.cpp
    src/battle/calc.cpp
    src/battle/opponent_belief.cpp
    src/battle/belief_tracker.cpp
    src/battle/opponent_model.cpp
    src/battle/request.cpp
    src/bot/agent/effective_agent.cpp
    src/bot/agent/random_agent.cpp
    src/bot/agent/smart_agent.cpp
    src/bot/agent/smart_agent_switch.cpp
    src/bot/agent/smart_agent_threat.cpp
    src/bot/agent/smart_agent_worlds.cpp
    src/bot/decision_log.cpp
    src/bot/eval/policy_features.cpp
    src/bot/eval/policy_prior.cpp
    src/bot/search/endgame.cpp
    src/bot/search/mcts.cpp
    src/bot/search/search.cpp
    src/bot/search/search_sim.cpp
    src/data/dex.cpp
    src/data/ids.cpp
    src/protocol/message.cpp
    src/util/config.cpp
)
target_include_directories(bot_core PUBLIC src)
target_link_libraries(bot_core PUBLIC nlohmann_json::nlohmann_json)
# Warnings for every target that links bot_core (PUBLIC propagates): the
# tree compiled at the compiler default until the 2026-08-26 audit.
if(NOT MSVC)
    target_compile_options(bot_core PUBLIC -Wall -Wextra -Wshadow)
    if(BOT_WERROR)
        target_compile_options(bot_core PUBLIC -Werror)
    endif()
endif()
if(BOT_BENCH)
    target_compile_definitions(bot_core PUBLIC BOT_BENCH=1)
endif()

# version.h (BOT_GIT_HASH) is regenerated on every build by the
# cmake/GitVersion.cmake script; configure_file inside it only rewrites
# the header when the hash changed, so nothing recompiles needlessly.
set(BOT_VERSION_DIR ${CMAKE_BINARY_DIR}/generated)
add_custom_target(bot_version
    COMMAND ${CMAKE_COMMAND}
        -DSOURCE_DIR=${CMAKE_SOURCE_DIR}
        -DOUTPUT_FILE=${BOT_VERSION_DIR}/version.h
        -DPROJECT_VERSION=${PROJECT_VERSION}
        -DCMAKE_BUILD_TYPE=${CMAKE_BUILD_TYPE}
        -P ${CMAKE_SOURCE_DIR}/cmake/GitVersion.cmake
    BYPRODUCTS ${BOT_VERSION_DIR}/version.h
    COMMENT "Refreshing version.h from git")

add_executable(showdown-bot
    src/main.cpp
    src/battle/battle_manager.cpp
    src/net/login.cpp
    src/net/login_session.cpp
    src/net/send_queue.cpp
    src/net/showdown_client.cpp
)
target_link_libraries(showdown-bot PRIVATE bot_core ixwebsocket::ixwebsocket)
target_include_directories(showdown-bot PRIVATE ${BOT_VERSION_DIR})
add_dependencies(showdown-bot bot_version)

enable_testing()

# One test target per suite, all linking bot_core. The data directory is
# passed explicitly (argv[1]) so the suites do not depend on the cwd.
function(bot_test name source)
    add_executable(${name} tests/${source})
    target_link_libraries(${name} PRIVATE bot_core)
    add_test(NAME ${name} COMMAND ${name} ${CMAKE_SOURCE_DIR}/data)
endfunction()

bot_test(dex-test dex_test.cpp)
bot_test(battle-state-test battle_state_test.cpp)
bot_test(calc-test calc_test.cpp)
bot_test(search-test search_test.cpp)
bot_test(agent-test agent_test.cpp)
bot_test(mcts-test mcts_test.cpp)
bot_test(policy-prior-test policy_prior_test.cpp)
bot_test(request-test request_test.cpp)
bot_test(protocol-test protocol_test.cpp)
bot_test(belief-test belief_test.cpp)

add_executable(send-queue-test tests/send_queue_test.cpp src/net/send_queue.cpp)
target_include_directories(send-queue-test PRIVATE src)
add_test(NAME send-queue-test COMMAND send-queue-test)

# battle_manager lives outside bot_core (it needs the network layer): its
# suite links the manager and the net sources directly, on a client that
# is never connected.
add_executable(battle-manager-test tests/battle_manager_test.cpp
    src/battle/battle_manager.cpp src/net/login.cpp src/net/login_session.cpp
    src/net/send_queue.cpp src/net/showdown_client.cpp)
target_link_libraries(battle-manager-test PRIVATE bot_core ixwebsocket::ixwebsocket)
add_test(NAME battle-manager-test COMMAND battle-manager-test ${CMAKE_SOURCE_DIR}/data)

add_executable(replay-extract tools/replay_extract.cpp)
target_link_libraries(replay-extract PRIVATE bot_core)

add_executable(policy-featurize tools/policy_featurize.cpp)
target_link_libraries(policy-featurize PRIVATE bot_core)

add_executable(sim-fidelity tools/sim_fidelity.cpp)
target_link_libraries(sim-fidelity PRIVATE bot_core)

# Deterministic decision dump for behaviour-preserving refactors (Step 2).
add_executable(golden-replay tools/golden_replay.cpp)
target_link_libraries(golden-replay PRIVATE bot_core)

# Opponent-model sampler vs the real generator's sample (Step 3).
add_executable(sampler-check tools/sampler_check.cpp)
target_link_libraries(sampler-check PRIVATE bot_core)

# Step 8 measurement tools: the full-game self-play driver (regression gate;
# `--quick` is the ctest smoke) and the turn-model fidelity tool.
add_executable(selfplay tools/selfplay.cpp)
target_link_libraries(selfplay PRIVATE bot_core)
add_test(NAME selfplay-smoke COMMAND selfplay --data ${CMAKE_SOURCE_DIR}/data --quick)

add_executable(turn-fidelity tools/turn_fidelity.cpp)
target_link_libraries(turn-fidelity PRIVATE bot_core)

add_executable(think-calibration tools/think_calibration.cpp)
target_link_libraries(think-calibration PRIVATE bot_core)

# Step 7 offline gate: the opponent belief state scored against the eventual
# reveals of the replay corpus (docs/belief-state-2026-08-27.md).
add_executable(belief-eval tools/belief_eval.cpp)
target_link_libraries(belief-eval PRIVATE bot_core)
# Step 7 live half: the decision-flip metric of the belief's world weights on
# corpus positions (pre-registered band 3-25%).
add_executable(belief-flip tools/belief_flip.cpp)
target_link_libraries(belief-flip PRIVATE bot_core)
