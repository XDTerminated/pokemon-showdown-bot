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

    // (c) Live-profile tendency reweight: the SAME position priced twice —
    // once with a heavy-pivot profile (observed 0.6 over 20 decisions;
    // shrunk = (8*0.152 + 0.6*20)/28 = 0.472, ratio 3.1 clamps to the 2.0
    // cap), once unprofiled. The switch rows must gain strictly more total
    // mass under the profile, and the 0.65/n uniform floor (applied AFTER
    // the reweight) must survive on every row.
    {
        search::SimState s;
        s.us.mons.push_back(makeMon(dex, "Heatran", 80, {"magmastorm"}));
        s.them.mons.push_back(makeMon(dex, "Weavile", 80, {"iceshard", "swordsdance"}));
        s.them.mons.push_back(makeMon(dex, "Rotom-Wash", 80, {"hydropump"}));
        s.them.mons.push_back(makeMon(dex, "Garchomp", 80, {"earthquake"}));
        std::vector<search::Action> theirs = {
            {search::Action::Move, "iceshard", 0, false},
            {search::Action::Move, "swordsdance", 0, false},
            {search::Action::Switch, "", 1, false},
            {search::Action::Switch, "", 2, false},
        };
        const auto base = policy::opponentActionPriors(s, theirs, dex);
        s.themProfile.pivotRate = 0.6;
        s.themProfile.decisions = 20;
        const auto prof = policy::opponentActionPriors(s, theirs, dex);
        CHECK(base.size() == 4 && prof.size() == 4);
        CHECK(std::abs(base[0] + base[1] + base[2] + base[3] - 1.0) < 1e-9);
        CHECK(std::abs(prof[0] + prof[1] + prof[2] + prof[3] - 1.0) < 1e-9);
        // Switch mass strictly up, move mass strictly down (mass conserves).
        CHECK(prof[2] + prof[3] > base[2] + base[3] + 1e-9);
        CHECK(prof[0] + prof[1] < base[0] + base[1] - 1e-9);
        // The blend floor: 0.65 uniform share of n=4 rows, reweight or not.
        for (int i = 0; i < 4; ++i) {
            CHECK(prof[i] >= 0.65 / 4.0 - 1e-12);
            CHECK(base[i] >= 0.65 / 4.0 - 1e-12);
        }
        // Unknown rates (-1) leave the setup/status classes untouched: only
        // pivotRate was set, so a profile with ALL rates unknown must
        // reproduce the unprofiled numbers exactly.
        search::SimState s2 = s;
        s2.themProfile = search::OpponentProfile{};
        s2.themProfile.decisions = 20;  // decisions without rates: still no-op
        const auto same = policy::opponentActionPriors(s2, theirs, dex);
        for (int i = 0; i < 4; ++i) CHECK(std::abs(same[i] - base[i]) < 1e-12);
    }

    if (failures == 0) {
        std::printf("OK: policy prior checks passed\n");
        return 0;
    }
    std::printf("%d check(s) failed\n", failures);
    return 1;
}
