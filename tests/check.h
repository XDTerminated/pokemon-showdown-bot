// Shared test-suite plumbing: the CHECK macro, the failure counter, the
// pass/fail epilogue and the dex loader. Every suite under tests/ includes
// this instead of carrying its own copy.
#pragma once

#include <cstdio>
#include <exception>
#include <optional>
#include <string>

#include "data/dex.h"

// Failure counter shared by every CHECK in the translation unit.
inline int g_failures = 0;

#define CHECK(cond)                                                       \
    do {                                                                  \
        if (!(cond)) {                                                    \
            std::printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond);   \
            ++g_failures;                                                 \
        }                                                                 \
    } while (0)

// Prints the suite verdict and returns the process exit code.
inline int finishSuite(const char* name) {
    if (g_failures == 0) {
        std::printf("OK: all %s checks passed\n", name);
        return 0;
    }
    std::printf("%d %s check(s) failed\n", g_failures, name);
    return 1;
}

// Loads the dex from argv[1] (CMake passes ${CMAKE_SOURCE_DIR}/data) or
// "data" relative to the cwd. Prints a FAIL line and returns nullopt when
// the data directory is missing or malformed so the suite exits 1 instead
// of dying on an uncaught exception.
inline std::optional<data::Dex> loadDexOrFail(int argc, char** argv) {
    const std::string dataDir = argc > 1 ? argv[1] : "data";
    try {
        return data::Dex::load(dataDir);
    } catch (const std::exception& e) {
        std::printf("FAIL could not load dex: %s\n", e.what());
        return std::nullopt;
    }
}
