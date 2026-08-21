// MCTS engine sanity: policy prefers the winning line, budget respected.
#include <chrono>
#include <cmath>
#include <cstdio>
#include <string>

#include "bot/search/mcts.h"
#include "data/dex.h"

static int failures = 0;
#define CHECK(cond)                                                     \
    do {                                                                \
        if (!(cond)) {                                                  \
            std::printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond); \
            ++failures;                                                 \
        }                                                               \
    } while (0)

using namespace bot;

static search::SimMon makeMon(const data::Dex& dex, const std::string& species, int level,
                              std::vector<std::string> moves) {
    search::SimMon m;
    const data::Species* s = dex.species(species);
    m.c.level = level;
    if (s) {
        m.c.types = s->types;
        m.c.stats = battle::calc::estimateRandbatsStats(s->baseStats, level);
    }
    m.moves = std::move(moves);
    return m;
}

int main(int argc, char** argv) {
    data::Dex dex = data::Dex::load(argc > 1 ? argv[1] : "data");

    // 4x-KO move should dominate the policy.
    {
        search::SimState s;
        s.us.mons.push_back(makeMon(dex, "Garchomp", 80, {"earthquake", "dragonclaw"}));
        s.them.mons.push_back(makeMon(dex, "Heatran", 80, {"magmastorm", "earthpower"}));
        const auto start = std::chrono::steady_clock::now();
        auto policy = mcts::runSearch(s, dex, 800);
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::steady_clock::now() - start)
                            .count();
        CHECK(ms < 2400);  // budget respected within slack
        double eq = 0, best = 0;
        for (const auto& e : policy) {
            best = std::max(best, e.weight);
            if (e.action.kind == search::Action::Move && e.action.moveId == "earthquake") {
                eq = e.weight;
            }
        }
        CHECK(eq == best && eq > 0);
    }

    // Typeless-forme fallback: Minior-Green resolves to Rock/Flying.
    {
        const data::Species* minior = dex.species("Minior-Green");
        CHECK(minior && !minior->types.empty());
        CHECK(dex.randbats("Minior-Green") != nullptr);
    }

    // --- Regret matching at the root: the calibrated mix. ---
    {
        // Matching pennies (we win on a match): the only equilibrium is 50/50.
        const std::vector<double> mp = mcts::regretMatchRow({{1.0, 0.0}, {0.0, 1.0}});
        CHECK(mp.size() == 2);
        CHECK(std::abs(mp[0] - 0.5) < 0.05 && std::abs(mp[1] - 0.5) < 0.05);
        // A strictly dominated row gets ~no mass; the dominant one nearly all.
        const std::vector<double> dom = mcts::regretMatchRow({{0.8, 0.7}, {0.3, 0.2}});
        CHECK(dom[0] > 0.95 && dom[1] < 0.05);
        // Rock-paper-scissors-shaped 3x3: uniform.
        const std::vector<double> rps =
            mcts::regretMatchRow({{0.5, 0.0, 1.0}, {1.0, 0.5, 0.0}, {0.0, 1.0, 0.5}});
        for (double p : rps) CHECK(std::abs(p - 1.0 / 3.0) < 0.06);
        // Degenerate inputs never crash or NaN.
        CHECK(mcts::regretMatchRow({}).empty());
        const std::vector<double> one = mcts::regretMatchRow({{0.3, 0.9}});
        CHECK(one.size() == 1 && std::abs(one[0] - 1.0) < 1e-9);
    }
    {
        // Root policy carries a normalized mix alongside the visit shares.
        search::SimState s;
        s.us.mons.push_back(makeMon(dex, "Garchomp", 80, {"earthquake", "swordsdance"}));
        s.them.mons.push_back(makeMon(dex, "Heatran", 80, {"magmastorm", "earthpower"}));
        const auto policy = mcts::runSearch(s, dex, 300);
        double mixSum = 0;
        for (const auto& e : policy) {
            CHECK(e.mixProb >= 0.0 && e.mixProb <= 1.0);
            mixSum += e.mixProb;
        }
        CHECK(std::abs(mixSum - 1.0) < 1e-6);
    }

    if (failures == 0) {
        std::printf("OK: mcts checks passed\n");
        return 0;
    }
    std::printf("%d check(s) failed\n", failures);
    return 1;
}
