cmake_minimum_required(VERSION 3.21)
project(pokemon-showdown-bot VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

find_package(ixwebsocket CONFIG REQUIRED)
find_package(nlohmann_json CONFIG REQUIRED)

add_executable(showdown-bot
    src/main.cpp
    src/battle/battle_manager.cpp
    src/battle/battle_state.cpp
    src/battle/calc.cpp
    src/battle/opponent_model.cpp
    src/battle/randbats_items.cpp
    src/battle/request.cpp
    src/bot/decision_log.cpp
    src/bot/effective_agent.cpp
    src/bot/endgame.cpp
    src/bot/mcts.cpp
    src/bot/policy_prior.cpp
    src/bot/random_agent.cpp
    src/bot/search.cpp
    src/bot/smart_agent.cpp
    src/data/dex.cpp
    src/net/login.cpp
    src/net/send_queue.cpp
    src/net/showdown_client.cpp
    src/protocol/message.cpp
    src/util/config.cpp
)

target_include_directories(showdown-bot PRIVATE src)

target_link_libraries(showdown-bot PRIVATE
    ixwebsocket::ixwebsocket
    nlohmann_json::nlohmann_json
)

if(MINGW)
    # mbedtls/ixwebsocket need these Win32 libs (sockets, cert store, BCryptGenRandom).
    # Appended via STANDARD_LIBRARIES so they land at the END of the single-pass link line.
    set(CMAKE_CXX_STANDARD_LIBRARIES
        "${CMAKE_CXX_STANDARD_LIBRARIES} -lws2_32 -lcrypt32 -lbcrypt")
    # Statically link the GCC runtime so the exe runs without MSYS2 DLLs on PATH
    target_link_options(showdown-bot PRIVATE -static)
endif()

enable_testing()

add_executable(dex-test
    tests/dex_test.cpp
    src/data/dex.cpp
)
target_include_directories(dex-test PRIVATE src)
target_link_libraries(dex-test PRIVATE nlohmann_json::nlohmann_json)
if(MINGW)
    target_link_options(dex-test PRIVATE -static)
endif()

add_test(NAME dex-test
         COMMAND dex-test
         WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})

add_executable(battle-state-test
    tests/battle_state_test.cpp
    src/battle/battle_state.cpp
    src/protocol/message.cpp
)
target_include_directories(battle-state-test PRIVATE src)
if(MINGW)
    target_link_options(battle-state-test PRIVATE -static)
endif()

add_test(NAME battle-state-test COMMAND battle-state-test)

add_executable(calc-test
    tests/calc_test.cpp
    src/battle/calc.cpp
    src/data/dex.cpp
)
target_include_directories(calc-test PRIVATE src)
target_link_libraries(calc-test PRIVATE nlohmann_json::nlohmann_json)
if(MINGW)
    target_link_options(calc-test PRIVATE -static)
endif()

add_test(NAME calc-test
         COMMAND calc-test
         WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})

add_executable(search-test
    tests/search_test.cpp
    src/bot/endgame.cpp
    src/bot/search.cpp
    src/battle/battle_state.cpp
    src/battle/calc.cpp
    src/data/dex.cpp
)
target_include_directories(search-test PRIVATE src)
target_link_libraries(search-test PRIVATE nlohmann_json::nlohmann_json)
if(MINGW)
    target_link_options(search-test PRIVATE -static)
endif()

add_test(NAME search-test
         COMMAND search-test
         WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})

add_executable(agent-test
    tests/agent_test.cpp
    src/bot/decision_log.cpp
    src/bot/endgame.cpp
    src/bot/mcts.cpp
    src/bot/policy_prior.cpp
    src/bot/search.cpp
    src/bot/smart_agent.cpp
    src/battle/battle_state.cpp
    src/battle/calc.cpp
    src/battle/opponent_model.cpp
    src/battle/randbats_items.cpp
    src/data/dex.cpp
    src/protocol/message.cpp
)
target_include_directories(agent-test PRIVATE src)
target_link_libraries(agent-test PRIVATE nlohmann_json::nlohmann_json)
if(MINGW)
    target_link_options(agent-test PRIVATE -static)
endif()

add_test(NAME agent-test
         COMMAND agent-test
         WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})

add_executable(send-queue-test
    tests/send_queue_test.cpp
    src/net/send_queue.cpp
)
target_include_directories(send-queue-test PRIVATE src)
if(MINGW)
    target_link_options(send-queue-test PRIVATE -static)
endif()
add_test(NAME send-queue-test COMMAND send-queue-test)

add_executable(mcts-test
    tests/mcts_test.cpp
    src/bot/mcts.cpp
    src/bot/policy_prior.cpp
    src/bot/search.cpp
    src/battle/battle_state.cpp
    src/battle/calc.cpp
    src/data/dex.cpp
)
target_include_directories(mcts-test PRIVATE src)
target_link_libraries(mcts-test PRIVATE nlohmann_json::nlohmann_json)
if(MINGW)
    target_link_options(mcts-test PRIVATE -static)
endif()
add_test(NAME mcts-test
         COMMAND mcts-test
         WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})

add_executable(policy-prior-test
    tests/policy_prior_test.cpp
    src/bot/policy_prior.cpp
    src/battle/calc.cpp
    src/data/dex.cpp
)
target_include_directories(policy-prior-test PRIVATE src)
target_link_libraries(policy-prior-test PRIVATE nlohmann_json::nlohmann_json)
if(MINGW)
    target_link_options(policy-prior-test PRIVATE -static)
endif()
add_test(NAME policy-prior-test
         COMMAND policy-prior-test
         WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})

add_executable(replay-extract
    tools/replay_extract.cpp
    src/battle/battle_state.cpp
    src/protocol/message.cpp
)
target_include_directories(replay-extract PRIVATE src)
target_link_libraries(replay-extract PRIVATE nlohmann_json::nlohmann_json)
if(MINGW)
    target_link_options(replay-extract PRIVATE -static)
endif()

add_executable(sim-fidelity
    tools/sim_fidelity.cpp
    src/battle/battle_state.cpp
    src/battle/calc.cpp
    src/battle/opponent_model.cpp
    src/battle/randbats_items.cpp
    src/data/dex.cpp
    src/protocol/message.cpp
)
target_include_directories(sim-fidelity PRIVATE src)
target_link_libraries(sim-fidelity PRIVATE nlohmann_json::nlohmann_json)
if(MINGW)
    target_link_options(sim-fidelity PRIVATE -static)
endif()
