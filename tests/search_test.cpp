// Sanity checks for the maximin turn-simulator search.
#include <chrono>
#include <cstdio>
#include <string>

#include "bot/search.h"
#include "data/dex.h"

static int failures = 0;

#define CHECK(cond)                                                       \
    do {                                                                  \
        if (!(cond)) {                                                    \
            std::printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond);   \
            ++failures;                                                   \
        }                                                                 \
    } while (0)

using namespace bot::search;

static SimMon makeMon(const data::Dex& dex, const std::string& species, int level,
                      std::vector<std::string> moves) {
    SimMon m;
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
    const std::string dataDir = argc > 1 ? argv[1] : "data";
    data::Dex dex;
    try {
        dex = data::Dex::load(dataDir);
    } catch (const std::exception& e) {
        std::printf("FAIL could not load dex: %s\n", e.what());
        return 1;
    }

    // --- Scenario A: guaranteed 4x KO available -> search takes it. ---
    {
        SimState s;
        s.us.mons.push_back(makeMon(dex, "Garchomp", 80, {"earthquake", "dragonclaw"}));
        s.them.mons.push_back(makeMon(dex, "Heatran", 80, {"magmastorm", "earthpower"}));
        const SearchResult r = bestAction(s, dex, 2);
        CHECK(r.action.kind == Action::Move && r.action.moveId == "earthquake");
    }

    // --- Scenario B: passive active is Ground-bait; bench walls it -> switch. ---
    {
        SimState s;
        SimMon blissey = makeMon(dex, "Blissey", 80, {"softboiled"});
        blissey.c.hpPercent = 60;
        s.us.mons.push_back(blissey);  // active: can't touch Garchomp
        s.us.mons.push_back(makeMon(dex, "Corviknight", 80, {"bravebird", "roost"}));
        s.them.mons.push_back(makeMon(dex, "Garchomp", 80, {"earthquake", "stoneedge"}));
        const SearchResult r = bestAction(s, dex, 2);
        CHECK(r.action.kind == Action::Switch && r.action.switchTo == 1);
    }

    // --- Evaluate: healthier side scores higher. ---
    {
        SimState s;
        s.us.mons.push_back(makeMon(dex, "Garchomp", 80, {"earthquake"}));
        s.them.mons.push_back(makeMon(dex, "Heatran", 80, {"magmastorm"}));
        const double even = evaluate(s, dex);
        s.them.mons[0].c.hpPercent = 40;
        CHECK(evaluate(s, dex) > even);
    }

    // --- simulateTurn: faint triggers replacement; speed order respected. ---
    {
        SimState s;
        s.us.mons.push_back(makeMon(dex, "Garchomp", 80, {"earthquake"}));
        s.them.mons.push_back(makeMon(dex, "Heatran", 80, {"magmastorm"}));
        s.them.mons.push_back(makeMon(dex, "Toxapex", 80, {"surf"}));
        const SimState after = simulateTurn(s, {Action::Move, "earthquake", 0},
                                            {Action::Move, "magmastorm", 0}, dex);
        CHECK(after.them.mons[0].fainted());   // Heatran died to 4x EQ
        CHECK(after.them.active == 1);         // Toxapex replaced it
        CHECK(after.us.mons[0].c.hpPercent == 100);  // Garchomp outspeeds: no Magma Storm
    }

    // --- Regression: never click a status move that provably does nothing. ---
    // (Glare on an already-paralyzed target was live-observed pre-fix: maximin
    // flattening + a wide randomization band sampled the no-op.)
    {
        SimState s;
        SimMon serperior = makeMon(dex, "Serperior", 80, {"glare", "leafstorm", "substitute"});
        s.us.mons.push_back(serperior);
        SimMon target = makeMon(dex, "Azumarill", 80, {"playrough", "aquajet"});
        target.c.status = "par";  // already paralyzed
        s.them.mons.push_back(target);
        for (int i = 0; i < 10; ++i) {  // root is randomized: try repeatedly
            const SearchResult r = bestAction(s, dex, 2);
            CHECK(!(r.action.kind == Action::Move && r.action.moveId == "glare"));
        }
    }

    // --- Depth-3 search completes in sane time. ---
    {
        SimState s;
        s.us.mons.push_back(makeMon(dex, "Garchomp", 80, {"earthquake", "outrage", "swordsdance", "stoneedge"}));
        s.us.mons.push_back(makeMon(dex, "Corviknight", 80, {"bravebird", "roost", "defog", "bodypress"}));
        s.us.mons.push_back(makeMon(dex, "Blissey", 80, {"softboiled", "seismictoss", "thunderwave", "stealthrock"}));
        s.them.mons.push_back(makeMon(dex, "Heatran", 80, {"magmastorm", "earthpower", "flashcannon", "stealthrock"}));
        s.them.mons.push_back(makeMon(dex, "Toxapex", 80, {"surf", "toxic", "recover", "haze"}));
        s.them.hiddenCount = 4;
        const auto start = std::chrono::steady_clock::now();
        bestAction(s, dex, 3);
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::steady_clock::now() - start)
                            .count();
        std::printf("depth-3 search took %lld ms\n", static_cast<long long>(ms));
        CHECK(ms < 8000);
    }

    if (failures == 0) {
        std::printf("OK: all search checks passed\n");
        return 0;
    }
    std::printf("%d check(s) failed\n", failures);
    return 1;
}
