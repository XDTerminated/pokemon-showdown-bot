// Shared test-suite plumbing: the CHECK macro, the failure counter, the
// pass/fail epilogue, the dex loader and a small named-case registry. Every
// suite under tests/ includes this instead of carrying its own copy.
//
// Two styles coexist (Step 4 Q18): the older suites run their sections
// sequentially inside main() and finish with finishSuite(); newer suites
// declare TEST_CASE(name) { ... } blocks and let runRegisteredCases() run
// them — each case in its own try/catch (a crash in one section no longer
// hides the rest) and filterable from the command line (argv[2] is a
// substring of the case names to run).
#pragma once

#include <cstdio>
#include <cstring>
#include <exception>
#include <optional>
#include <string>
#include <vector>

#include "data/dex.h"

// Failure counter shared by every CHECK in the translation unit.
inline int g_failures = 0;

#define CHECK(cond)                                                     \
    do {                                                                \
        if (!(cond)) {                                                  \
            std::printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond); \
            ++g_failures;                                               \
        }                                                               \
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

// ---- named-case registry ----------------------------------------------------

struct TestCase {
    const char* name;
    void (*fn)();
};
inline std::vector<TestCase>& testRegistry() {
    static std::vector<TestCase> cases;
    return cases;
}
struct TestRegistrar {
    TestRegistrar(const char* name, void (*fn)()) { testRegistry().push_back({name, fn}); }
};
// TEST_CASE(name) { body } — registered at static-init time, run by
// runRegisteredCases(). The body sees CHECK and, when the suite loaded one,
// testDex() (see below).
#define TEST_CASE(name)                                        \
    static void name();                                        \
    static const TestRegistrar name##_registrar(#name, &name); \
    static void name()

// The dex a registry-style suite loaded in main() (nullptr when the suite
// runs without one).
inline const data::Dex* g_testDex = nullptr;
inline const data::Dex& testDex() {
    return *g_testDex;
}

// Runs every registered case whose name contains `filter` (argv[2]; empty =
// all), each under its own try/catch, and prints the suite verdict.
inline int runRegisteredCases(const char* suite, int argc, char** argv) {
    const char* filter = argc > 2 ? argv[2] : "";
    int ran = 0;
    for (const TestCase& c : testRegistry()) {
        if (*filter && std::strstr(c.name, filter) == nullptr) continue;
        ++ran;
        const int before = g_failures;
        try {
            c.fn();
        } catch (const std::exception& e) {
            std::printf("FAIL %s: uncaught exception: %s\n", c.name, e.what());
            ++g_failures;
        } catch (...) {
            std::printf("FAIL %s: uncaught non-standard exception\n", c.name);
            ++g_failures;
        }
        if (g_failures != before) {
            std::printf("  case %s: %d failure(s)\n", c.name, g_failures - before);
        }
    }
    std::printf("%d %s case(s) ran\n", ran, suite);
    return finishSuite(suite);
}
