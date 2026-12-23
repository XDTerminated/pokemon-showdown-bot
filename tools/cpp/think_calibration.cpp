// think-calibration: does a cheaper pool think-time preserve the decisions?
//
// The pool gauntlet runs at the production budget (6 s, 8 worlds) and yields
// ~55-70 games/h. A 2 s leg would triple the throughput IF it makes the same
// decisions often enough that the relative order of two builds is preserved.
// This tool measures that directly on the golden-replay agent positions
// (tools/golden_positions.h, seeded and synthetic, every pipeline stage
// exercised): for each position it runs the full SmartAgent::choose() at the
// FAST budget and at the SLOW budget and counts how often the two choices
// agree — and, as the noise floor, how often two SLOW runs with different
// seeds agree with each other (a wall-clock search is not reproducible even
// at a fixed seed: the iteration count moves with the machine load).
//
//   think-calibration <data_dir> [--positions N] [--fast MS] [--slow MS]
//                     [--worlds W] [--skip K] [--threads T]
//
// Reads: fast-vs-slow agreement, slow-vs-slow agreement (floor), the
// per-stage breakdown (shortcut stages never disagree — only the search
// rows carry information), and the wall clock. Interpretation and the
// measured number live in docs/internal/measurement-2026-08-27.md.

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <vector>

#include "battle/battle_state.h"
#include "battle/request.h"
#include "bot/agent/smart_agent.h"
#include "data/dex.h"
#include "golden_positions.h"

using namespace bot;

namespace {

struct Run {
    std::string choice;
    std::string stage;
    long long ms = 0;
};

Run decide(const data::Dex& dex, const battle::Request& req, const battle::BattleState& state,
           int timeMs, int worlds, int threads, unsigned seed) {
    SmartAgentOptions ao;
    ao.useMcts = true;
    ao.searchIterations = 0;
    ao.searchTimeMs = timeMs;
    ao.sampleWorlds = worlds;
    ao.searchThreads = threads;
    ao.seed = seed;
    SmartAgent agent(dex, ao);
    const auto t0 = std::chrono::steady_clock::now();
    Run r;
    r.choice = agent.choose(req, state);
    r.ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0)
            .count();
    r.stage = toString(agent.readout().stage);
    return r;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        std::fprintf(stderr,
                     "usage: think-calibration <data_dir> [--positions N] [--fast MS] [--slow MS] "
                     "[--worlds W] [--skip K] [--threads T]\n");
        return 2;
    }
    int positions = 40, fastMs = 2000, slowMs = 6000, worlds = 8, skip = 0, threads = 1;
    for (int i = 2; i + 1 < argc; i += 2) {
        if (!std::strcmp(argv[i], "--positions")) positions = std::atoi(argv[i + 1]);
        if (!std::strcmp(argv[i], "--fast")) fastMs = std::atoi(argv[i + 1]);
        if (!std::strcmp(argv[i], "--slow")) slowMs = std::atoi(argv[i + 1]);
        if (!std::strcmp(argv[i], "--worlds")) worlds = std::atoi(argv[i + 1]);
        if (!std::strcmp(argv[i], "--skip")) skip = std::atoi(argv[i + 1]);
        if (!std::strcmp(argv[i], "--threads")) threads = std::atoi(argv[i + 1]);
    }
    const data::Dex dex = data::Dex::load(argv[1]);
    std::printf("think-calibration: positions %d..%d fast=%dms slow=%dms worlds=%d threads=%d\n",
                skip, skip + positions - 1, fastMs, slowMs, worlds, threads);

    int n = 0, agreeFastSlow = 0, agreeSlowSlow = 0, searchRows = 0, searchAgreeFS = 0,
        searchAgreeSS = 0;
    long long fastTotal = 0, slowTotal = 0;
    std::map<std::string, std::pair<int, int>> byStage;  // stage -> (n, fast==slow)
    for (int k = skip; k < skip + positions; ++k) {
        golden::Gen g(dex, 5000u + static_cast<unsigned>(k));
        battle::Request req;
        battle::BattleState state;
        golden::buildAgentPosition(g, dex, k, req, state);
        const unsigned seed = 900u + static_cast<unsigned>(k);
        const Run slow = decide(dex, req, state, slowMs, worlds, threads, seed);
        const Run fast = decide(dex, req, state, fastMs, worlds, threads, seed);
        const Run slow2 = decide(dex, req, state, slowMs, worlds, threads, seed + 10007u);
        ++n;
        fastTotal += fast.ms;
        slowTotal += slow.ms + slow2.ms;
        const bool fs = fast.choice == slow.choice;
        const bool ss = slow.choice == slow2.choice;
        agreeFastSlow += fs;
        agreeSlowSlow += ss;
        auto& st = byStage[slow.stage];
        ++st.first;
        st.second += fs;
        const bool isSearch = slow.stage == "mcts" || slow.stage == "mctsMix";
        if (isSearch) {
            ++searchRows;
            searchAgreeFS += fs;
            searchAgreeSS += ss;
        }
        std::printf("pos %3d stage=%-16s slow=%-22s fast=%-22s slow'=%-22s %s%s  (%lld/%lld ms)\n",
                    k, slow.stage.c_str(), slow.choice.c_str(), fast.choice.c_str(),
                    slow2.choice.c_str(), fs ? "=" : "!", ss ? "=" : "!", slow.ms, fast.ms);
        std::fflush(stdout);
    }
    std::printf(
        "\nagreement fast-vs-slow: %d/%d = %.1f%%   slow-vs-slow (noise floor): %d/%d = "
        "%.1f%%\n",
        agreeFastSlow, n, n ? 100.0 * agreeFastSlow / n : 0.0, agreeSlowSlow, n,
        n ? 100.0 * agreeSlowSlow / n : 0.0);
    std::printf(
        "search rows only (mcts/mctsMix): fast-vs-slow %d/%d = %.1f%%   slow-vs-slow "
        "%d/%d = %.1f%%\n",
        searchAgreeFS, searchRows, searchRows ? 100.0 * searchAgreeFS / searchRows : 0.0,
        searchAgreeSS, searchRows, searchRows ? 100.0 * searchAgreeSS / searchRows : 0.0);
    for (const auto& [stage, v] : byStage) {
        std::printf("  stage %-16s n=%3d fast==slow %3d\n", stage.c_str(), v.first, v.second);
    }
    std::printf("mean wall: fast %.0f ms, slow %.0f ms\n",
                n ? static_cast<double>(fastTotal) / n : 0.0,
                n ? static_cast<double>(slowTotal) / (2 * n) : 0.0);
    return 0;
}
