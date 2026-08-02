// Agent-level regressions: the die-on-arrival switch veto ranking, the
// guaranteed-KO immune-switch-in guard, and predictSet's guaranteed moves.
#include <algorithm>
#include <cstdio>
#include <string>
#include <vector>

#include "battle/battle_state.h"
#include "battle/calc.h"
#include "battle/opponent_model.h"
#include "battle/request.h"
#include "bot/smart_agent.h"
#include "data/dex.h"
#include "protocol/message.h"

static int failures = 0;

#define CHECK(cond)                                                       \
    do {                                                                  \
        if (!(cond)) {                                                    \
            std::printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond);   \
            ++failures;                                                   \
        }                                                                 \
    } while (0)

static battle::TeamSlot makeSlot(const data::Dex& dex, const std::string& species,
                                 int level, std::vector<std::string> moves,
                                 int hpPercent, bool active) {
    battle::TeamSlot slot;
    slot.ident = "p1: " + species;
    slot.details = species + ", L" + std::to_string(level);
    battle::calc::Stats stats;
    if (const data::Species* s = dex.species(species)) {
        stats = battle::calc::estimateRandbatsStats(s->baseStats, level);
    }
    slot.stats = {stats.atk, stats.def, stats.spa, stats.spd, stats.spe};
    const int maxHp = stats.hp > 0 ? stats.hp : 100;
    slot.condition = hpPercent <= 0
                         ? "0 fnt"
                         : std::to_string(maxHp * hpPercent / 100) + "/" +
                               std::to_string(maxHp);
    slot.active = active;
    slot.moves = std::move(moves);
    return slot;
}

static battle::BattleState makeState(const std::string& frame) {
    battle::BattleState state;
    for (const auto& msg : protocol::parseFrame(frame)) {
        state.observe(msg, "ourbot");
    }
    return state;
}

static bool contains(const std::vector<std::string>& list, const std::string& v) {
    return std::find(list.begin(), list.end(), v) != list.end();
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

    // --- Regression: when EVERY switch candidate dies on arrival (expected
    // damage), pick the best-surviving one instead of disabling the veto
    // (a full-HP Sneasler was fed to a +6 Eiscue while a mon that survived
    // the same hit sat on the bench). +6 Facade kills both candidates on
    // expected damage; Slowbro's survival margin is far better than frail
    // Mienshao's, so it must eat the hit despite Mienshao's better matchup
    // scores (SE Close Combat + speed). ---
    {
        const std::string frame =
            ">battle-gen9randombattle-1\n"
            "|player|p1|OurBot|169|\n"
            "|switch|p1a: Us|Garchomp, L80|100/100\n"
            "|switch|p2a: Foe|Ursaring, L84|100/100\n"
            "|move|p2a: Foe|Facade|p1a: Us\n"
            "|-boost|p2a: Foe|atk|6\n"
            "|faint|p1a: Us\n";
        const battle::BattleState state = makeState(frame);
        battle::Request req;
        req.forceSwitch = true;
        req.team.push_back(makeSlot(dex, "Garchomp", 80, {"earthquake"}, 0, true));
        req.team.push_back(makeSlot(dex, "Slowbro", 80, {"scald"}, 100, false));
        req.team.push_back(makeSlot(dex, "Mienshao", 80, {"closecombat"}, 100, false));
        bot::SmartAgent agent(dex, 2);
        for (int i = 0; i < 5; ++i) {  // switch picks randomize ties: try repeatedly
            CHECK(agent.choose(req, state) == "switch 2");
        }
    }

    // --- Regression: the guaranteed-KO shortcut must not fire while a revealed
    // teammate is immune to the chosen move (4 gKO turns were wasted into
    // immune switch-ins in one session). Garchomp EQ is a guaranteed KO on
    // Magnezone; a revealed EQ-immune Corviknight bench mon sends the decision
    // through the search instead. ---
    {
        const std::string base =
            ">battle-gen9randombattle-2\n"
            "|player|p1|OurBot|169|\n"
            "|switch|p1a: Us|Garchomp, L80|100/100\n"
            "|switch|p2a: Foe|Magnezone, L80|100/100\n";
        battle::Request req;
        req.moves.push_back({"earthquake", "Earthquake", 16, false});
        req.team.push_back(makeSlot(dex, "Garchomp", 80, {"earthquake"}, 100, true));
        req.team.push_back(makeSlot(dex, "Blissey", 80, {"seismictoss"}, 100, false));

        {  // Control: no immune teammate revealed -> the shortcut fires.
            const battle::BattleState state = makeState(base);
            bot::SmartAgent agent(dex, 2);
            CHECK(agent.choose(req, state) == "move 1");
            CHECK(agent.lastDecision() == "guaranteed KO");
        }
        {  // EQ-immune Corviknight on their bench -> fall through to search.
            const battle::BattleState state = makeState(
                base +
                "|switch|p2a: Bird|Corviknight, L80|100/100\n"
                "|switch|p2a: Foe|Magnezone, L80|100/100\n");
            bot::SmartAgent agent(dex, 2);
            agent.choose(req, state);
            CHECK(agent.lastDecision() != "guaranteed KO");
        }
    }

    // --- predictSet: moves present in EVERY compatible role are guaranteed
    // (they get pinned into all sampled MCTS worlds; three stay-in deaths came
    // from worlds that lacked an all-roles move like Diamond Storm). ---
    {
        battle::ObservedPokemon diancie;
        diancie.species = "Diancie";
        diancie.details = "Diancie, L82";
        const battle::PredictedSet p = battle::predictSet(diancie, dex);
        CHECK(contains(p.guaranteedMoves, "diamondstorm"));
        CHECK(contains(p.guaranteedMoves, "earthpower"));
        CHECK(!contains(p.guaranteedMoves, "calmmind"));  // only in one of two roles
        for (const auto& m : p.guaranteedMoves) {
            CHECK(contains(p.possibleMoves, m));  // intersection within the union
        }

        battle::ObservedPokemon avalugg;
        avalugg.species = "Avalugg-Hisui";
        avalugg.details = "Avalugg-Hisui, L90";
        CHECK(contains(battle::predictSet(avalugg, dex).guaranteedMoves, "avalanche"));
    }

    if (failures == 0) {
        std::printf("OK: all agent checks passed\n");
        return 0;
    }
    std::printf("%d check(s) failed\n", failures);
    return 1;
}
