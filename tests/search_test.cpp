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

    // --- Regression: Toxic Spikes poison switch-ins (a mon died to unpriced
    // layers in session 6); grounded Poison-types absorb them instead. ---
    {
        SimState s;
        s.us.mons.push_back(makeMon(dex, "Garchomp", 80, {"earthquake"}));
        s.us.mons.push_back(makeMon(dex, "Azumarill", 80, {"playrough"}));  // grounded
        s.us.mons.push_back(makeMon(dex, "Heatran", 80, {"magmastorm"}));   // Steel: immune
        s.us.mons.push_back(makeMon(dex, "Toxapex", 80, {"surf"}));         // Poison: absorbs
        s.us.cond.toxicSpikes = 2;
        s.them.mons.push_back(makeMon(dex, "Blissey", 80, {"seismictoss"}));

        const Action noop{Action::Move, "", 0, false};
        SimState after = simulateTurn(s, {Action::Switch, "", 1, false}, noop, dex);
        CHECK(after.us.mons[1].c.status == "tox");  // 2 layers = badly poisoned

        s.us.cond.toxicSpikes = 1;
        after = simulateTurn(s, {Action::Switch, "", 1, false}, noop, dex);
        CHECK(after.us.mons[1].c.status == "psn");  // 1 layer = regular poison

        s.us.cond.toxicSpikes = 2;
        after = simulateTurn(s, {Action::Switch, "", 2, false}, noop, dex);
        CHECK(after.us.mons[2].c.status.empty());   // Steel-type unaffected
        CHECK(after.us.cond.toxicSpikes == 2);

        after = simulateTurn(s, {Action::Switch, "", 3, false}, noop, dex);
        CHECK(after.us.mons[3].c.status.empty());
        CHECK(after.us.cond.toxicSpikes == 0);      // absorbed by grounded Poison
    }

    // --- Regression: evaluate() fears +4 Def when bodyPressThreat is set even
    // though bodypress is absent from the (sampled) concrete move set. ---
    {
        SimState s;
        s.us.mons.push_back(makeMon(dex, "Garchomp", 80, {"earthquake"}));
        SimMon regi = makeMon(dex, "Regirock", 80, {"rockslide", "irondefense"});
        regi.c.boosts.def = 4;
        s.them.mons.push_back(regi);
        const double noFlag = evaluate(s, dex);
        s.them.mons[0].bodyPressThreat = true;
        const double withFlag = evaluate(s, dex);
        CHECK(withFlag <= noFlag - 200);  // fear term is 70*(4-1) = 210
    }

    // --- Regression: Encore vetoed on encored / setup-lastMove / no-lastMove
    // targets (bot Encored a +3 Comfey INTO Calm Mind). ---
    {
        SimState s;
        s.us.mons.push_back(makeMon(dex, "Blissey", 80, {"encore", "flamethrower"}));
        SimMon comfey = makeMon(dex, "Comfey", 80, {"calmmind", "drainingkiss"});
        s.them.mons.push_back(comfey);
        const auto hasEncore = [](const std::vector<Action>& actions) {
            for (const auto& a : actions) {
                if (a.kind == Action::Move && a.moveId == "encore") return true;
            }
            return false;
        };
        const auto filtered = [&](const SimState& state) {
            std::vector<Action> actions = legalActionsFor(state.us, false, dex);
            filterUselessMoves(actions, state, true, dex);
            return actions;
        };
        CHECK(!hasEncore(filtered(s)));  // no last move -> guaranteed fail
        s.them.mons[0].lastMove = "calmmind";
        CHECK(!hasEncore(filtered(s)));  // locking them into setup helps them
        s.them.mons[0].lastMove = "drainingkiss";
        CHECK(hasEncore(filtered(s)));   // damaging last move: Encore is fine
        s.them.mons[0].encored = true;
        CHECK(!hasEncore(filtered(s)));  // re-Encore fails
    }

    // --- Regression: status moves into a known Lum Berry are wasted turns
    // (Will-O-Wisp into Frisk-revealed Lum: burn cured same turn). ---
    {
        SimState s;
        s.us.mons.push_back(makeMon(dex, "Blissey", 80, {"willowisp", "flamethrower"}));
        SimMon target = makeMon(dex, "Garchomp", 80, {"earthquake"});
        target.c.item = "lumberry";
        s.them.mons.push_back(target);
        std::vector<Action> actions = legalActionsFor(s.us, false, dex);
        filterUselessMoves(actions, s, true, dex);
        for (const auto& a : actions) {
            CHECK(!(a.kind == Action::Move && a.moveId == "willowisp"));
        }
    }

    // --- Regression: Rest's 2-turn sleep is a free setup window — veto it
    // while a healthy opponent may carry a boosting move (a 29/288 Ursaring
    // Rested as a Swords Dance Sawsbuck entered; it reached +6 and swept). ---
    {
        SimState s;
        SimMon ursaring = makeMon(dex, "Ursaring", 84, {"rest", "facade"});
        ursaring.c.hpPercent = 60;
        s.us.mons.push_back(ursaring);
        s.them.mons.push_back(makeMon(dex, "Sawsbuck", 88, {"swordsdance", "hornleech"}));
        const auto hasRest = [](const std::vector<Action>& actions) {
            for (const auto& a : actions) {
                if (a.kind == Action::Move && a.moveId == "rest") return true;
            }
            return false;
        };
        const auto filtered = [&](const SimState& state) {
            std::vector<Action> actions = legalActionsFor(state.us, false, dex);
            filterUselessMoves(actions, state, true, dex);
            return actions;
        };
        CHECK(!hasRest(filtered(s)));  // healthy setup carrier: sleep = free turns
        s.them.mons[0].c.hpPercent = 40;
        CHECK(hasRest(filtered(s)));   // opponent below half: Rest is usable again
        s.them.mons[0].c.hpPercent = 100;
        s.them.mons[0].moves = {"hornleech"};
        CHECK(hasRest(filtered(s)));   // no setup move anywhere: fine
        s.them.mons[0].setupThreat = true;  // union has setup even if this set doesn't
        CHECK(!hasRest(filtered(s)));
    }

    // --- Regression: confused attackers pay the expected self-hit in the sim
    // (Outrage at +4 while confused killed our own sweeper from full). ---
    {
        SimState s;
        SimMon chomp = makeMon(dex, "Garchomp", 80, {"earthquake"});
        chomp.confused = true;
        s.us.mons.push_back(chomp);
        s.them.mons.push_back(makeMon(dex, "Corviknight", 80, {"roost"}));  // EQ-immune
        const SimState after = simulateTurn(s, {Action::Move, "earthquake", 0, false},
                                            {Action::Move, "", 0, false}, dex);
        CHECK(after.us.mons[0].c.hpPercent < 100);  // expected confusion chip landed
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
