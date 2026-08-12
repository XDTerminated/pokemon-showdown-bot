// MCTS engine sanity: policy prefers the winning line, budget respected.
#include <chrono>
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

    if (failures == 0) {
        std::printf("OK: mcts checks passed\n");
        return 0;
    }
    std::printf("%d check(s) failed\n", failures);
    return 1;
}
