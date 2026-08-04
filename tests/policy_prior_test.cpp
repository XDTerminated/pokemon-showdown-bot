// Parity + behavior checks for the exported im2 opponent policy prior.
#include <cmath>
#include <cstdio>
#include <string>

#include "bot/policy_net.h"
#include "bot/policy_prior.h"
#include "data/dex.h"

static int failures = 0;

#define CHECK(cond)                                                       \
    do {                                                                  \
        if (!(cond)) {                                                    \
            std::printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond);   \
            ++failures;                                                   \
        }                                                                 \
    } while (0)

using namespace bot;

static search::SimMon makeMon(const data::Dex& dex, const std::string& species, int level,
                              std::vector<std::string> moves) {
    search::SimMon m;
    const data::Species* s = dex.species(species);
    m.c.level = level;
    m.c.species = species;
    if (s) {
        m.c.types = s->types;
        m.c.stats = battle::calc::estimateRandbatsStats(s->baseStats, level);
    }
    m.moves = std::move(moves);
    return m;
}

int main(int argc, char** argv) {
    data::Dex dex = data::Dex::load(argc > 1 ? argv[1] : "data");

    // (a) Parity: the exported net reproduces the embedded reference vectors
    // (raw features -> score BEFORE row softmax) from im2_export.py.
    for (int k = 0; k < 5; ++k) {
        const double got = pn::policyScoreNet(&pn::kTestInputs[k * pn::kFeatures]);
        CHECK(std::abs(got - pn::kTestOutputs[k]) < 1e-6);
    }

    // (b) Behavioral: the opponent (Weavile) holds a 4x super-effective STAB
    // kill (Ice Beam vs Garchomp) next to a 0-damage status move into an
    // immune target (Thunder Wave vs Ground). A human clicks the kill; the
    // prior must rank it above the status move.
    {
        search::SimState s;
        s.us.mons.push_back(makeMon(dex, "Garchomp", 80, {"earthquake"}));
        s.them.mons.push_back(makeMon(dex, "Weavile", 80, {"icebeam", "thunderwave"}));
        std::vector<search::Action> theirs = {
            {search::Action::Move, "icebeam", 0, false},
            {search::Action::Move, "thunderwave", 0, false},
        };
        const auto p = policy::opponentActionPriors(s, theirs, dex);
        CHECK(p.size() == 2);
        CHECK(std::abs(p[0] + p[1] - 1.0) < 1e-9);
        CHECK(p[0] > p[1]);  // kill beats the do-nothing status click
        // 50/50 uniform blend floor: the model must never zero-out an action
        // (a pure softmax would push the status move far below 0.25).
        CHECK(p[1] >= 0.5 / 2.0 - 1e-12);
        CHECK(p[0] <= 0.5 + 0.5 / 2.0 + 1e-12);
    }

    // Switch priors stay well-defined: a bench candidate gets a probability
    // strictly inside the blend bounds alongside move candidates.
    {
        search::SimState s;
        s.us.mons.push_back(makeMon(dex, "Heatran", 80, {"magmastorm"}));
        s.them.mons.push_back(makeMon(dex, "Weavile", 80, {"iceshard"}));
        s.them.mons.push_back(makeMon(dex, "Rotom-Wash", 80, {"hydropump"}));
        std::vector<search::Action> theirs = {
            {search::Action::Move, "iceshard", 0, false},
            {search::Action::Switch, "", 1, false},
        };
        const auto p = policy::opponentActionPriors(s, theirs, dex);
        CHECK(p.size() == 2);
        CHECK(std::abs(p[0] + p[1] - 1.0) < 1e-9);
        CHECK(p[0] > 0.0 && p[1] > 0.0);
    }

    if (failures == 0) {
        std::printf("OK: policy prior checks passed\n");
        return 0;
    }
    std::printf("%d check(s) failed\n", failures);
    return 1;
}
