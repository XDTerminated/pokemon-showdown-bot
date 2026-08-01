cmake_minimum_required(VERSION 3.21)
project(pokemon-showdown-bot VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

find_package(ixwebsocket CONFIG REQUIRED)
find_package(nlohmann_json CONFIG REQUIRED)

add_executable(showdown-bot
    src/main.cpp
)

target_include_directories(showdown-bot PRIVATE src)

target_link_libraries(showdown-bot PRIVATE
    ixwebsocket::ixwebsocket
    nlohmann_json::nlohmann_json
)

if(MINGW)
    # ws2_32/crypt32 are needed by ixwebsocket's TLS + sockets on Windows
    target_link_libraries(showdown-bot PRIVATE ws2_32 crypt32)
endif()
