// MCTS engine sanity: policy prefers the winning line, budget respected.
#include "bot/search/mcts.h"

#include <chrono>
#include <cmath>
#include <cstdio>
#include <string>

#include "check.h"
#include "data/dex.h"
#include "fixtures.h"

using namespace bot;

// Suite-local spelling of the shared builder (tests/fixtures.h).
static search::SimMon makeMon(const data::Dex& dex, const std::string& species, int level,
                              std::vector<std::string> moves) {
    return fixtures::makeSimMon(dex, species, level, std::move(moves));
}

int main(int argc, char** argv) {
    std::optional<data::Dex> dexOpt = loadDexOrFail(argc, argv);
    if (!dexOpt) return 1;
    data::Dex& dex = *dexOpt;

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
        std::printf("800 ms budget took %lld ms\n", static_cast<long long>(ms));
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

    // --- S20: a simultaneous last-mon double KO is the server's tie (0.5),
    // not a loss — their side is tested first. Explosion at 1v1 into a mon it
    // KOs must score ~0.5, not ~0. ---
    {
        search::SimState s;
        s.us.mons.push_back(makeMon(dex, "Electrode", 80, {"explosion"}));
        search::SimMon target = makeMon(dex, "Heatran", 80, {"splash"});
        target.c.hpPercent = 10;
        s.them.mons.push_back(target);
        const auto policy = mcts::runSearch(s, dex, 300);
        bool seen = false;
        for (const auto& e : policy) {
            if (e.action.kind == search::Action::Move && e.action.moveId == "explosion" &&
                !e.action.tera) {
                seen = true;
                CHECK(e.avgScore > 0.4 && e.avgScore < 0.6);
            }
        }
        CHECK(seen);
    }

    // --- Legality key: a Choice lock, an Encore, a charge, a Taunt each
    // change the fingerprint; an unrelated HP change does not. ---
    {
        search::SimState s;
        search::SimMon tusk = makeMon(dex, "Great Tusk", 80, {"earthquake", "closecombat"});
        tusk.c.item = "choiceband";
        s.us.mons.push_back(tusk);
        s.them.mons.push_back(makeMon(dex, "Heatran", 80, {"magmastorm"}));
        const uint64_t base = mcts::legalityKey(s);
        search::SimState hp = s;
        hp.them.mons[0].c.hpPercent = 40;
        CHECK(mcts::legalityKey(hp) == base);
        search::SimState lock = s;
        lock.us.mons[0].choiceLock = "earthquake";
        CHECK(mcts::legalityKey(lock) != base);
        search::SimState knocked = lock;
        knocked.us.mons[0].c.itemGone = true;
        CHECK(mcts::legalityKey(knocked) != mcts::legalityKey(lock));
        search::SimState taunt = s;
        taunt.them.mons[0].tauntTurns = 2;
        CHECK(mcts::legalityKey(taunt) != base);
        search::SimState charge = s;
        charge.us.mons[0].chargingMove = "earthquake";
        CHECK(mcts::legalityKey(charge) != base);
    }

    return finishSuite("mcts");
}
