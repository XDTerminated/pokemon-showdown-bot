// Agent-level regressions: the die-on-arrival switch veto ranking, the
// guaranteed-KO immune-switch-in guard, and predictSet's guaranteed moves.
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <map>
#include <random>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "battle/battle_state.h"
#include "battle/belief_tracker.h"
#include "battle/calc.h"
#include "battle/opponent_model.h"
#include "battle/request.h"
#include "bot/agent/sack.h"
#include "bot/agent/smart_agent.h"
#include "bot/decision_log.h"
#include "bot/eval/win_prob.h"
#include "bot/search/search.h"
#include "check.h"
#include "data/dex.h"
#include "fixtures.h"
#include "protocol/message.h"

using fixtures::makeSlot;
// Per-process temp-file suffix: concurrent ctest runs must not share a log.
static std::string uniqueSuffix() {
    return std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
}

using fixtures::makeSimMon;
using fixtures::makeState;

static bool contains(const std::vector<std::string>& list, const std::string& v) {
    return std::find(list.begin(), list.end(), v) != list.end();
}

// The hand-written rules the search replaced by default on 2026-12-22 (sacks,
// no-progress, priority finisher ...). They still ship behind their gates, so
// the checks that pin them run with the old set switched on.
static bot::SmartAgentOptions handRules(int searchDepth = 2) {
    bot::SmartAgentOptions o;
    o.searchDepth = searchDepth;
    o.gates = bot::Gates::handRules();
    return o;
}

// The fix35 heuristic stages that fix36 gated OFF by default (docs/gates.md
// results ledger): the guaranteed-KO shortcut and the two finish rules.
// Every check that pins what those stages do (fire, or refuse to fire on a
// veto) constructs its agent from this so the pin stays meaningful; a
// default-constructed `SmartAgent(dex, 2)` is the shipped (gated-off) bot.
static bot::SmartAgentOptions legacyGates(int searchDepth = 2) {
    bot::SmartAgentOptions o = handRules(searchDepth);
    o.gates.gko = true;
    o.gates.finishRule = true;
    o.gates.finishDiscipline = true;
    return o;
}

int main(int argc, char** argv) {
    std::optional<data::Dex> dexOpt = loadDexOrFail(argc, argv);
    if (!dexOpt) return 1;
    data::Dex& dex = *dexOpt;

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
        agent.seed(1);  // a seeded agent is reproducible: one check, no retries
        CHECK(agent.choose(req, state) == "switch 2");
    }

    // --- Regression: the guaranteed-KO shortcut must not fire while a revealed
    // teammate is immune to the chosen move (4 gKO turns were wasted into
    // immune switch-ins in one session). Garchomp EQ is a guaranteed KO on
    // Magnezone; a revealed EQ-immune Corviknight bench mon sends the decision
    // through the search instead. Their side's tera is already SPENT (revealed
    // on Gholdengo) so the tera-blank veto — Magnezone can roll tera Flying —
    // stays out of this test's way. ---
    {
        const std::string base =
            ">battle-gen9randombattle-2\n"
            "|player|p1|OurBot|169|\n"
            "|switch|p1a: Us|Garchomp, L80|100/100\n"
            "|switch|p2a: Spent|Gholdengo, L80|100/100\n"
            "|-terastallize|p2a: Spent|Steel\n"
            "|switch|p2a: Foe|Magnezone, L80|100/100\n";
        battle::Request req;
        req.moves.push_back({"earthquake", 16, false});
        req.team.push_back(makeSlot(dex, "Garchomp", 80, {"earthquake"}, 100, true));
        req.team.push_back(makeSlot(dex, "Blissey", 80, {"seismictoss"}, 100, false));

        {  // Control: no immune teammate revealed -> the shortcut fires.
            const battle::BattleState state = makeState(base);
            bot::SmartAgent agent(dex, legacyGates());
            CHECK(agent.choose(req, state) == "move 1");
            CHECK(agent.readout().stage == bot::Stage::GuaranteedKO);
            // Gate flags (docs/gates.md): gate_gko off routes the same
            // position through the search (the click still lands, the stage
            // does not), all other gates untouched.
            bot::SmartAgentOptions gated = legacyGates();
            gated.gates.gko = false;
            bot::SmartAgent noGko(dex, gated);
            noGko.seed(3);
            CHECK(noGko.choose(req, state) == "move 1");
            CHECK(noGko.readout().stage != bot::Stage::GuaranteedKO);
            CHECK(noGko.readout().reason.rfind("search", 0) == 0);
            // fix36 (docs/gates.md ledger): the shortcut is OFF by default —
            // a default-constructed agent on the classic gKO fixture routes
            // through the search and still clicks the KO move.
            bot::SmartAgent shipped(dex, 2);
            shipped.seed(3);
            CHECK(shipped.choose(req, state) == "move 1");
            CHECK(shipped.readout().stage != bot::Stage::GuaranteedKO);
            CHECK(shipped.readout().reason.rfind("search", 0) == 0);
        }
        {  // EQ-immune Corviknight on their bench, EQ our only damaging move
           // (we'd be left helpless) -> fall through to search.
            const battle::BattleState state =
                makeState(base +
                          "|switch|p2a: Bird|Corviknight, L80|100/100\n"
                          "|switch|p2a: Foe|Magnezone, L80|100/100\n");
            bot::SmartAgent agent(dex, legacyGates());
            agent.choose(req, state);
            CHECK(agent.readout().stage != bot::Stage::GuaranteedKO);
        }
        {  // Same immune bench mon, but Stone Edge answers Corviknight: take
           // the free KO — if they switch the immune mon in, we hit it next
           // turn (the blanket guard suppressed real KOs).
            const battle::BattleState state =
                makeState(base +
                          "|switch|p2a: Bird|Corviknight, L80|100/100\n"
                          "|switch|p2a: Foe|Magnezone, L80|100/100\n");
            battle::Request reqWithAnswer = req;
            reqWithAnswer.moves.push_back({"stoneedge", 8, false});
            reqWithAnswer.team[0] =
                makeSlot(dex, "Garchomp", 80, {"earthquake", "stoneedge"}, 100, true);
            bot::SmartAgent agent(dex, legacyGates());
            CHECK(agent.choose(reqWithAnswer, state) == "move 1");
            CHECK(agent.readout().stage == bot::Stage::GuaranteedKO);
        }
    }

    // --- Tera-blank gKO veto (re-added): with their tera UNSPENT, Magnezone
    // can roll tera Flying and blank the "guaranteed" Earthquake outright —
    // the shortcut must fall through to the search, which prices the tera
    // branch (3 of 21 audited gKO firings were tera-falsified). ---
    {
        const battle::BattleState state = makeState(
            ">battle-gen9randombattle-7\n"
            "|player|p1|OurBot|169|\n"
            "|switch|p1a: Us|Garchomp, L80|100/100\n"
            "|switch|p2a: Foe|Magnezone, L80|100/100\n");
        battle::Request req;
        req.moves.push_back({"earthquake", 16, false});
        req.team.push_back(makeSlot(dex, "Garchomp", 80, {"earthquake"}, 100, true));
        req.team.push_back(makeSlot(dex, "Blissey", 80, {"seismictoss"}, 100, false));
        bot::SmartAgent agent(dex, legacyGates());
        agent.choose(req, state);
        CHECK(agent.readout().stage != bot::Stage::GuaranteedKO);
    }

    // --- Revenge bonus is ADDITIVE: the opponent's Corviknight sits at 18%;
    // Garchomp outspeeds it and Stone Edge covers its remaining HP, so its
    // chip + speed + revenge stack must outrank Torkoal's bigger raw chip
    // (Lava Plume ~55% scored higher under chip-only ranking, feeding the
    // slow mon instead of just ending the threat). ---
    {
        const std::string frame =
            ">battle-gen9randombattle-4\n"
            "|player|p1|OurBot|169|\n"
            "|switch|p1a: Us|Blissey, L80|100/100\n"
            "|switch|p2a: Foe|Corviknight, L80|18/100\n"
            "|move|p2a: Foe|Brave Bird|p1a: Us\n"
            "|faint|p1a: Us\n";
        const battle::BattleState state = makeState(frame);
        battle::Request req;
        req.forceSwitch = true;
        req.team.push_back(makeSlot(dex, "Blissey", 80, {"seismictoss"}, 0, true));
        req.team.push_back(makeSlot(dex, "Garchomp", 80, {"stoneedge"}, 100, false));
        req.team.push_back(makeSlot(dex, "Torkoal", 80, {"lavaplume"}, 100, false));
        bot::SmartAgent agent(dex, 2);
        agent.seed(1);
        CHECK(agent.choose(req, state) == "switch 2");
    }

    // --- Scored sack: when EVERY candidate is doomed AND the census-implied
    // P(win) cost of the sweep exceeds 0.08 (win_prob.h; the calibrated form
    // of the old raw sweepPenalty > 80 — the census's survivability gate
    // still means the threat must be reasonably healthy), sack the lowest
    // stake (HP + revenge + chip) instead of the best survival margin, and
    // hard-preserve revenge killers. Mid-game, roughly even material: 4 more
    // opponent mons revealed (3 down), turn 10 — at even material a full
    // sweep census is well over the 0.08 P(win) bar. A +6 Ursaring at 60% HP
    // kills all three on arrival; Mienshao (20%, outspeeds and CC covers 60%)
    // revenges, so despite being the lowest-HP mon it must be preserved and
    // Torkoal (lower stake than Slowbro) fed. ---
    {
        const std::string frame =
            ">battle-gen9randombattle-5\n"
            "|player|p1|OurBot|169|\n"
            "|switch|p1a: Us|Garchomp, L80|100/100\n"
            "|switch|p2a: Down1|Sylveon, L84|100/100\n"
            "|faint|p2a: Down1\n"
            "|switch|p2a: Down2|Skarmory, L84|100/100\n"
            "|faint|p2a: Down2\n"
            "|switch|p2a: Down3|Corviknight, L84|100/100\n"
            "|faint|p2a: Down3\n"
            "|switch|p2a: Bench|Dunsparce, L84|100/100\n"
            "|switch|p2a: Foe|Ursaring, L84|100/100\n"
            "|-boost|p2a: Foe|atk|6\n"
            "|-damage|p2a: Foe|60/100\n"
            "|move|p2a: Foe|Facade|p1a: Us\n"
            "|faint|p1a: Us\n"
            "|turn|10\n";
        const battle::BattleState state = makeState(frame);
        battle::Request req;
        req.forceSwitch = true;
        req.team.push_back(makeSlot(dex, "Garchomp", 80, {"earthquake"}, 0, true));
        req.team.push_back(makeSlot(dex, "Slowbro", 80, {"scald"}, 80, false));
        req.team.push_back(makeSlot(dex, "Mienshao", 80, {"closecombat"}, 20, false));
        req.team.push_back(makeSlot(dex, "Torkoal", 80, {"lavaplume"}, 40, false));
        bot::SmartAgent fresh(dex, handRules());  // fresh sack memory
        fresh.seed(1);
        CHECK(fresh.choose(req, state) == "switch 4");
        CHECK(fresh.readout().stage == bot::Stage::Sack);
    }

    // --- predictSet: role.moves is the POOL the generator draws 4 from, so a
    // role only pins moves when its pool is exactly 4; any compatible role
    // with a bigger pool voids all certainty (regression: pool-wide pins made
    // every sampled MCTS world identical for 52% of species). ---
    {
        // Diancie: Bulky Setup pool is exactly 4, but Bulky Attacker's is 6 —
        // with both compatible, nothing is guaranteed.
        battle::ObservedPokemon diancie;
        diancie.species = "Diancie";
        diancie.details = "Diancie, L82";
        const battle::PredictedSet p = battle::predictSet(diancie, dex);
        CHECK(p.guaranteedMoves.empty());
        CHECK(contains(p.possibleMoves, "diamondstorm"));  // union still full

        // Revealed Calm Mind filters to the pool-4 Bulky Setup role alone:
        // all four of its moves are certain.
        battle::ObservedPokemon setupDiancie = diancie;
        setupDiancie.moves = {"calmmind"};
        const battle::PredictedSet ps = battle::predictSet(setupDiancie, dex);
        CHECK(contains(ps.guaranteedMoves, "calmmind"));
        CHECK(contains(ps.guaranteedMoves, "diamondstorm"));
        CHECK(contains(ps.guaranteedMoves, "drainingkiss"));
        CHECK(contains(ps.guaranteedMoves, "earthpower"));
        for (const auto& m : ps.guaranteedMoves) {
            CHECK(contains(ps.possibleMoves, m));  // intersection within the union
        }

        // Avalugg-Hisui's only role has a 5-move pool: nothing is certain.
        battle::ObservedPokemon avalugg;
        avalugg.species = "Avalugg-Hisui";
        avalugg.details = "Avalugg-Hisui, L90";
        CHECK(battle::predictSet(avalugg, dex).guaranteedMoves.empty());

        // Bastiodon's only role has a pool of exactly 4: all of it is certain.
        battle::ObservedPokemon bastiodon;
        bastiodon.species = "Bastiodon";
        bastiodon.details = "Bastiodon, L92";
        const battle::PredictedSet pb = battle::predictSet(bastiodon, dex);
        CHECK(contains(pb.guaranteedMoves, "bodypress"));
        CHECK(contains(pb.guaranteedMoves, "irondefense"));
        CHECK(pb.guaranteedMoves.size() == 4);
    }

    // --- sampleMoveset: each sampled world draws its 4 moves from ONE
    // compatible role's pool (cross-role unions built sets no real mon runs,
    // and pinned pools collapsed world diversity). ---
    {
        // Diancie's two role pools, as ids.
        const std::vector<std::string> bulkySetup = {"calmmind", "diamondstorm", "drainingkiss",
                                                     "earthpower"};
        const std::vector<std::string> bulkyAttacker = {"bodypress", "diamondstorm", "earthpower",
                                                        "moonblast", "rockpolish",   "stealthrock"};
        const auto subsetOf = [](const std::vector<std::string>& moves,
                                 const std::vector<std::string>& pool) {
            for (const auto& m : moves) {
                if (!contains(pool, m)) return false;
            }
            return true;
        };

        battle::ObservedPokemon diancie;
        diancie.species = "Diancie";
        diancie.details = "Diancie, L82";
        std::mt19937 rng(12345);
        std::vector<std::vector<std::string>> distinct;
        for (int i = 0; i < 30; ++i) {
            std::vector<std::string> moves = battle::sampleMoveset(diancie, dex, rng);
            CHECK(moves.size() == 4);
            CHECK(subsetOf(moves, bulkySetup) || subsetOf(moves, bulkyAttacker));
            std::sort(moves.begin(), moves.end());
            if (std::find(distinct.begin(), distinct.end(), moves) == distinct.end()) {
                distinct.push_back(moves);
            }
        }
        CHECK(distinct.size() > 1);  // worlds must actually vary again

        // A revealed Bulky Attacker-only move constrains every sample to that
        // role: no Bulky Setup exclusives can ever appear alongside it.
        battle::ObservedPokemon attackerDiancie = diancie;
        attackerDiancie.moves = {"moonblast"};
        for (int i = 0; i < 30; ++i) {
            const std::vector<std::string> moves = battle::sampleMoveset(attackerDiancie, dex, rng);
            CHECK(moves.size() == 4);
            CHECK(contains(moves, "moonblast"));  // revealed moves are seeded
            CHECK(subsetOf(moves, bulkyAttacker));
            CHECK(!contains(moves, "calmmind") && !contains(moves, "drainingkiss"));
        }
    }

    // --- Churn tiebreak: a repeat switch (turnsSinceSwitch_ <= 1) must still
    // be allowed when staying in is lethal (the old blanket veto blocked 18%
    // of search-chosen switches and fed mons, falling back to raw damage).
    // Heal-only Blissey at 40% dies to the revealed Garchomp's EQ; the
    // search's only sensible row is the EQ-immune Corviknight switch. ---
    {
        const std::string frame =
            ">battle-gen9randombattle-3\n"
            "|player|p1|OurBot|169|\n"
            "|switch|p1a: Us|Blissey, L80|100/100\n"
            "|switch|p2a: Foe|Garchomp, L80|100/100\n"
            "|move|p2a: Foe|Earthquake|p1a: Us\n";
        const battle::BattleState state = makeState(frame);
        bot::SmartAgent agent(dex, handRules());
        // Prime the churn counter to 0 with a forced switch...
        battle::Request forceReq;
        forceReq.forceSwitch = true;
        forceReq.team.push_back(makeSlot(dex, "Garchomp", 80, {"earthquake"}, 0, true));
        forceReq.team.push_back(makeSlot(dex, "Blissey", 80, {"softboiled"}, 40, false));
        forceReq.team.push_back(
            makeSlot(dex, "Corviknight", 80, {"bravebird", "roost"}, 100, false));
        agent.choose(forceReq, state);
        // ...then the very next turn the search's switch must not be blocked.
        battle::Request req;
        req.moves.push_back({"softboiled", 16, false});
        req.team.push_back(makeSlot(dex, "Garchomp", 80, {"earthquake"}, 0, false));
        req.team.push_back(makeSlot(dex, "Blissey", 80, {"softboiled"}, 40, true));
        req.team.push_back(makeSlot(dex, "Corviknight", 80, {"bravebird", "roost"}, 100, false));
        const std::string choice = agent.choose(req, state);
        CHECK(choice.rfind("switch", 0) == 0);
    }

    // The shipped search leaves a lethal stay too: Blissey at 40% in front of a
    // faster Garchomp's Earthquake, an immune Corviknight and more on the bench.
    {
        const battle::BattleState state = makeState(
            ">battle-gen9randombattle-3\n"
            "|player|p1|OurBot|169|\n"
            "|switch|p1a: Us|Blissey, L80|100/100\n"
            "|switch|p2a: Foe|Garchomp, L80|100/100\n"
            "|move|p2a: Foe|Earthquake|p1a: Us\n"
            "|turn|9\n");
        battle::Request req;
        req.moves.push_back({"softboiled", 16, false});
        req.moves.push_back({"seismictoss", 16, false});
        req.team.push_back(makeSlot(dex, "Garchomp", 80, {"earthquake"}, 0, false));
        req.team.push_back(makeSlot(dex, "Blissey", 80, {"softboiled", "seismictoss"}, 40, true));
        req.team.push_back(makeSlot(dex, "Corviknight", 80, {"bravebird", "roost"}, 100, false));
        req.team.push_back(makeSlot(dex, "Slowbro", 80, {"scald", "slackoff"}, 100, false));
        req.team.push_back(
            makeSlot(dex, "Magnezone", 80, {"thunderbolt", "flashcannon"}, 100, false));
        int switched = 0;
        for (unsigned seed = 100; seed < 105; ++seed) {
            bot::SmartAgentOptions o;
            o.useMcts = true;
            o.sampleWorlds = 32;
            o.searchIterations = 2000;
            o.seed = seed;
            bot::SmartAgent agent(dex, o);
            switched += agent.choose(req, state).rfind("switch", 0) == 0;
        }
        CHECK(switched >= 3);
    }

    // --- Recoil hard-veto: never PREFER a recoil move whose expected recoil
    // is lethal from our current HP — unless it guarantees the KO (trading
    // the last sliver for a kill is fine). When it is the ONLY move, the
    // empty-evals re-admission must still choose it explicitly rather than
    // bailing to a blind "default". ---
    {
        const std::string frame =
            ">battle-gen9randombattle-8\n"
            "|player|p1|OurBot|169|\n"
            "|switch|p1a: Us|Corviknight, L80|8/100\n"
            "|switch|p2a: Foe|Garchomp, L80|100/100\n";
        const battle::BattleState state = makeState(frame);
        battle::Request req;
        req.moves.push_back({"bravebird", 16, false});
        req.team.push_back(makeSlot(dex, "Corviknight", 80, {"bravebird"}, 8, true));
        bot::SmartAgent agent(dex, 2);
        // Only move = forced anyway: re-admitted and picked, never "default".
        CHECK(agent.choose(req, state) == "move 1");

        // With a safe alternative, the lethal-recoil row must lose to it.
        battle::Request twoMoves = req;
        twoMoves.moves.push_back({"irondefense", 16, false});
        twoMoves.team[0] = makeSlot(dex, "Corviknight", 80, {"bravebird", "irondefense"}, 8, true);
        CHECK(agent.choose(twoMoves, state) != "move 1");

        battle::Request healthy = req;  // at full HP the same click is fine
        healthy.team[0] = makeSlot(dex, "Corviknight", 80, {"bravebird"}, 100, true);
        CHECK(agent.choose(healthy, state) == "move 1");

        // Guaranteed-KO exception: vs a 3% target the trade is allowed.
        const battle::BattleState lowFoe = makeState(
            ">battle-gen9randombattle-9\n"
            "|player|p1|OurBot|169|\n"
            "|switch|p1a: Us|Corviknight, L80|8/100\n"
            "|switch|p2a: Foe|Garchomp, L80|100/100\n"
            "|-damage|p2a: Foe|3/100\n");
        CHECK(agent.choose(req, lowFoe) == "move 1");
    }

    // --- HP-truncation regression: a mon at 2/262 HP truncated to hpPercent 0,
    // which made the recoil veto's selfPct >= ourHp true for EVERY move (0 >=
    // 0) and dropped them all — 9 blind server-picked turns in one game. At a
    // sliver of HP the bot must still pick its move itself. ---
    {
        const battle::BattleState state = makeState(
            ">battle-gen9randombattle-13\n"
            "|player|p1|OurBot|169|\n"
            "|switch|p1a: Us|Corviknight, L80|1/100\n"
            "|switch|p2a: Foe|Garchomp, L80|100/100\n");
        battle::Request req;
        req.moves.push_back({"bravebird", 16, false});
        req.team.push_back(makeSlot(dex, "Corviknight", 80, {"bravebird"}, 1, true));
        bot::SmartAgent agent(dex, 2);
        CHECK(agent.choose(req, state) == "move 1");
        CHECK(agent.readout().reason != "bailout: no usable moves");
    }

    // --- Status hard-filters: hazards already up / target already seeded are
    // dead clicks the agent must never even list as options. ---
    {
        const std::string base =
            ">battle-gen9randombattle-10\n"
            "|player|p1|OurBot|169|\n"
            "|switch|p1a: Us|Garchomp, L80|100/100\n"
            "|switch|p2a: Foe|Blissey, L80|100/100\n";
        battle::Request req;
        req.moves.push_back({"stealthrock", 16, false});
        req.moves.push_back({"leechseed", 16, false});
        req.team.push_back(makeSlot(dex, "Garchomp", 80, {"stealthrock", "leechseed"}, 100, true));

        {  // Both no-ops (SR up, target seeded): the hard filters drop them,
           // then the empty-evals re-admission still picks a move itself
           // (a blind "default" logs nothing and cedes the pick).
            const battle::BattleState state =
                makeState(base +
                          "|-sidestart|p2: Opponent|move: Stealth Rock\n"
                          "|-start|p2a: Foe|move: Leech Seed\n");
            bot::SmartAgent agent(dex, 2);
            CHECK(agent.choose(req, state).rfind("move", 0) == 0);
        }
        {  // Fresh field: both are live options again.
            const battle::BattleState state = makeState(base);
            bot::SmartAgent agent(dex, 2);
            CHECK(agent.choose(req, state) != "default");
        }
    }

    // --- Bulk-revenge tier: a SLOW mon that survives the typical incoming hit
    // with >5% margin and whose best attack covers their current HP earns +35
    // (outspeed-revenge stays 60; a frail mon that dies on arrival gets 0). ---
    {
        const battle::BattleState state = makeState(
            ">battle-gen9randombattle-11\n"
            "|player|p1|OurBot|169|\n"
            "|switch|p1a: Us|Blissey, L80|100/100\n"
            "|switch|p2a: Foe|Corviknight, L80|18/100\n"
            "|move|p2a: Foe|Brave Bird|p1a: Us\n");
        const battle::ObservedPokemon* opp = state.opponentActive();
        CHECK(opp != nullptr);
        bot::SmartAgent agent(dex, 2);
        // Torkoal: far slower than Corviknight, no priority, but Lava Plume
        // covers 18% and it survives the typical Brave Bird comfortably.
        const battle::TeamSlot torkoal = makeSlot(dex, "Torkoal", 80, {"lavaplume"}, 100, false);
        CHECK(agent.revengeBonus(torkoal, *opp, state) == 35);
        // Garchomp outspeeds and covers: the full 60, not the bulk tier.
        const battle::TeamSlot chomp = makeSlot(dex, "Garchomp", 80, {"stoneedge"}, 100, false);
        CHECK(agent.revengeBonus(chomp, *opp, state) == 60);
        // The same Torkoal at 8% no longer survives the hit: no revenge credit.
        const battle::TeamSlot frail = makeSlot(dex, "Torkoal", 80, {"lavaplume"}, 8, false);
        CHECK(agent.revengeBonus(frail, *opp, state) == 0);
    }

    // --- Finish discipline: opposing active under 15% HP and staying in is
    // not lethal -> every switch row is hard-vetoed; the bot must attack
    // (six audited losses turned on refusing to finish a sub-5%-HP mon).
    // Torkoal's Lava Plume into Blissey's huge HP is NOT a guaranteed KO even
    // at 14%, so the decision reaches the search rather than the gKO shortcut. ---
    {
        const battle::BattleState state = makeState(
            ">battle-gen9randombattle-12\n"
            "|player|p1|OurBot|169|\n"
            "|switch|p1a: Us|Torkoal, L80|100/100\n"
            "|switch|p2a: Foe|Blissey, L80|14/100\n");
        battle::Request req;
        req.moves.push_back({"lavaplume", 16, false});
        req.team.push_back(makeSlot(dex, "Torkoal", 80, {"lavaplume"}, 100, true));
        req.team.push_back(makeSlot(dex, "Corviknight", 80, {"bravebird", "roost"}, 100, false));
        bot::SmartAgent agent(dex, legacyGates());
        agent.seed(1);
        CHECK(agent.choose(req, state).rfind("move", 0) == 0);
        CHECK(agent.readout().vetoedSwitches == std::vector<size_t>{1});  // the veto
    }

    // --- fix36 (docs/gates.md ledger): both finish rules are OFF by default.
    // A sub-15% opponent with a covering finisher (Garchomp EQ into a 12%
    // Blissey) and a zero-damage move on the request: the default agent's
    // decision comes from the search with every row intact — no switch row
    // vetoed at the root, the Stealth Rock row still in the candidate table.
    // With the fix35 finish rules (and the shortcut off, so it cannot
    // pre-empt) the same position loses the zero-damage row and the switch. ---
    {
        const battle::BattleState state = makeState(
            ">battle-gen9randombattle-12b\n"
            "|player|p1|OurBot|169|\n"
            "|switch|p1a: Us|Garchomp, L80|100/100\n"
            "|switch|p2a: Foe|Blissey, L80|12/100\n");
        battle::Request req;
        req.moves.push_back({"earthquake", 16, false});
        req.moves.push_back({"stealthrock", 32, false});
        req.team.push_back(makeSlot(dex, "Garchomp", 80, {"earthquake", "stealthrock"}, 100, true));
        req.team.push_back(makeSlot(dex, "Corviknight", 80, {"bravebird", "roost"}, 100, false));
        const auto hasRow = [](const bot::DecisionReadout& r, const std::string& key) {
            for (const auto& c : r.candidates) {
                if (c.key == key) return true;
            }
            return false;
        };
        bot::SmartAgentOptions shippedOpts;  // gates at their defaults
        shippedOpts.useMcts = true;
        shippedOpts.searchIterations = 200;
        shippedOpts.sampleWorlds = 2;
        shippedOpts.searchThreads = 1;
        shippedOpts.seed = 5;
        bot::SmartAgent shipped(dex, shippedOpts);
        CHECK(shipped.choose(req, state).rfind("move", 0) == 0);
        CHECK(shipped.readout().stage == bot::Stage::Mcts ||
              shipped.readout().stage == bot::Stage::MctsMix);
        CHECK(shipped.readout().reason.rfind("search", 0) == 0);
        CHECK(shipped.readout().vetoedSwitches.empty());   // no finish discipline
        CHECK(hasRow(shipped.readout(), "mstealthrock"));  // no finish rule
        CHECK(hasRow(shipped.readout(), "mearthquake"));

        bot::SmartAgentOptions finishOpts = shippedOpts;
        finishOpts.gates = legacyGates().gates;
        finishOpts.gates.gko = false;
        bot::SmartAgent finish(dex, finishOpts);
        CHECK(finish.choose(req, state) == "move 1");
        CHECK(finish.readout().vetoedSwitches == std::vector<size_t>{1});
        CHECK(!hasRow(finish.readout(), "mstealthrock"));
    }

    // --- Phantom-bench sampling: hidden opponents drawn per the generation
    // rules — species/sister clause, <= 2 per type, one SR setter per team,
    // <= 1 Tera Blast user, tera-matching attack, >= 2 attacks outside Bulky
    // Support. ---
    {
        battle::ObservedPokemon lead;
        lead.species = "Garchomp";
        lead.details = "Garchomp, L80";
        lead.moves = {"stealthrock"};  // the team's SR setter is revealed
        const std::vector<battle::ObservedPokemon> revealed{lead};
        std::mt19937 rng(7);
        for (int trial = 0; trial < 15; ++trial) {
            const std::vector<battle::SampledOpponent> team =
                battle::sampleHiddenTeam(revealed, 5, dex, rng);
            CHECK(team.size() == 5);
            std::map<std::string, int> typeCount;
            const data::Species* leadSp = dex.species("Garchomp");
            for (const data::Type t : leadSp->types) ++typeCount[std::string(data::typeName(t))];
            std::vector<std::string> names{"Garchomp"};
            int teraBlastUsers = 0, webSetters = 0;
            for (const auto& hm : team) {
                CHECK(!contains(names, hm.species));  // species clause
                names.push_back(hm.species);
                const data::Species* sp = dex.species(hm.species);
                CHECK(sp != nullptr);
                for (const data::Type t : sp->types) ++typeCount[std::string(data::typeName(t))];
                CHECK(!contains(hm.moves, "stealthrock"));  // one SR setter/team
                if (contains(hm.moves, "stickyweb")) ++webSetters;
                if (contains(hm.moves, "terablast")) ++teraBlastUsers;

                // Find the sampled role's pool for the per-role move rules.
                const data::RandbatsSet* set = dex.randbats(hm.species);
                CHECK(set != nullptr);
                const data::RandbatsRole* role = nullptr;
                for (const auto& r : set->roles) {
                    // (Two of a species' roles can share a name.)
                    const bool fits = std::all_of(hm.moves.begin(), hm.moves.end(),
                                                  [&](const auto& m) { return contains(r.moves, m); });
                    if (r.name == hm.role && fits) role = &r;
                }
                CHECK(role != nullptr);
                CHECK(hm.moves.size() == std::min<size_t>(4, role->moves.size()));
                for (const auto& m : hm.moves) CHECK(contains(role->moves, m));

                int attacks = 0, poolAttacks = 0;
                bool teraAttack = false, poolHasTeraAttack = false;
                for (const auto& m : role->moves) {
                    const data::MoveData* md = dex.move(m);
                    if (!md || md->category == data::MoveCategory::Status) continue;
                    ++poolAttacks;
                    // The generator never forces a NO_STAB move (Dragon Tail, Sucker
                    // Punch, ...) in to satisfy the tera rule.
                    if (md->type == data::typeFromName(hm.teraType) &&
                        battle::countsTowardStabRules(m)) {
                        poolHasTeraAttack = true;
                    }
                }
                for (const auto& m : hm.moves) {
                    const data::MoveData* md = dex.move(m);
                    if (!md || md->category == data::MoveCategory::Status) continue;
                    ++attacks;
                    if (md->type == data::typeFromName(hm.teraType) || m == "terablast")
                        teraAttack = true;
                }
                if (hm.role != "Bulky Support") {
                    CHECK(attacks >= std::min(2, poolAttacks));
                    if (poolHasTeraAttack) CHECK(teraAttack);
                }
            }
            for (const auto& [type, count] : typeCount) CHECK(count <= 2);
            CHECK(teraBlastUsers <= 1);
            CHECK(webSetters <= 1);
        }
    }

    // --- Tera gate uses the calibrated P(win) (win_prob.h): block only a
    // nearly-lost game (P < 0.10) or a board with NO opponent revealed; the
    // last mon is never blocked. Replaces the raw delta < -60 proxy. ---
    {
        CHECK(!bot::SmartAgent::teraGateBlocks(0.50, 1, false));
        CHECK(!bot::SmartAgent::teraGateBlocks(0.10, 1, false));  // edge: allowed
        CHECK(bot::SmartAgent::teraGateBlocks(0.09, 1, false));   // nearly lost
        CHECK(bot::SmartAgent::teraGateBlocks(0.50, 0, false));   // nothing revealed
        CHECK(!bot::SmartAgent::teraGateBlocks(0.01, 0, true));   // last mon: never
        // One revealed mon is enough, and a mildly losing P doesn't block.
        CHECK(!bot::SmartAgent::teraGateBlocks(0.30, 1, false));
    }

    // --- Fitted win-prob calibration (win_prob.h == tools/ml/calibration.json):
    // sanity anchors on the exact coefficients. ---
    {
        // Even opening (turn 1, 6v6 with 5 hidden, full HP, no hazards) sits
        // near — slightly below, per the hidden-count coefficient — 50%.
        const double open = bot::winProbability(0, 6, 6, 100, 100, 1, 5, 0, 0);
        CHECK(open > 0.35 && open < 0.55);
        // Monotone in v, with the ±400 clip active.
        CHECK(bot::winProbability(200, 6, 6, 100, 100, 1, 5, 0, 0) > open);
        CHECK(std::abs(bot::winProbability(400, 6, 6, 100, 100, 1, 5, 0, 0) -
                       bot::winProbability(1000, 6, 6, 100, 100, 1, 5, 0, 0)) < 1e-12);
        // Material dominates late: up 2 mons is winning, down 2 is losing.
        CHECK(bot::winProbability(0, 4, 2, 80, 80, 20, 0, 0, 0) > 0.6);
        CHECK(bot::winProbability(0, 2, 4, 80, 80, 20, 0, 0, 0) < 0.3);
        // Hazards on our side hurt; the same stack on theirs helps.
        CHECK(bot::winProbability(0, 4, 4, 80, 80, 10, 0, 4, 0) <
              bot::winProbability(0, 4, 4, 80, 80, 10, 0, 0, 4));
        // hazardScore = 2*SR + spikes + tspikes + web.
        battle::SideConditions sc;
        sc.stealthRock = true;
        sc.spikes = 2;
        sc.toxicSpikes = 1;
        sc.stickyWeb = true;
        CHECK(std::abs(bot::hazardScore(sc) - 6.0) < 1e-12);
    }

    // --- Sampled worlds contain no kHidden term: every hidden slot is
    // phantom-populated (hiddenCount 0, 6 real mons), and the per-world root
    // eval on an even 6v6 opening is unbiased — the unsampled root's flat
    // 140/hidden placeholders skewed the turn-1 median to −111. ---
    {
        const battle::BattleState state = makeState(
            ">battle-gen9randombattle-19\n"
            "|player|p1|OurBot|169|\n"
            "|switch|p1a: Us|Garchomp, L80|100/100\n"
            "|switch|p2a: Foe|Garchomp, L80|100/100\n");
        bot::search::SimState sim;
        // Full 4-move sets and an item each, like real randbats mons — a bare
        // team would read as materially poorer than the sampled benches and
        // fake a bias that isn't the root's.
        const auto add = [&](bot::search::SimSide& side, const std::string& species,
                             std::vector<std::string> moves) {
            bot::search::SimMon m;
            m.c.level = 80;
            m.c.species = species;
            m.c.item = "leftovers";
            if (const data::Species* sp = dex.species(species)) {
                m.c.types = sp->types;
                m.c.stats = battle::calc::estimateRandbatsStats(sp->baseStats, 80);
                m.c.nfe = sp->nfe;
            }
            m.moves = std::move(moves);
            side.mons.push_back(std::move(m));
        };
        add(sim.us, "Garchomp", {"earthquake", "stoneedge", "dragonclaw", "swordsdance"});
        add(sim.us, "Corviknight", {"bravebird", "bodypress", "roost", "defog"});
        add(sim.us, "Blissey", {"seismictoss", "softboiled", "thunderwave", "stealthrock"});
        add(sim.us, "Heatran", {"magmastorm", "earthpower", "flashcannon", "stealthrock"});
        add(sim.us, "Toxapex", {"surf", "sludgebomb", "recover", "haze"});
        add(sim.us, "Azumarill", {"playrough", "aquajet", "liquidation", "bellydrum"});
        add(sim.them, "Garchomp", {"earthquake", "stoneedge"});
        sim.them.hiddenCount = 5;

        bot::SmartAgent agent(dex, 2);
        double sum = 0;
        const int kWorlds = 12;
        for (int w = 0; w < kWorlds; ++w) {
            const bot::search::SimState world = agent.sampleWorld(sim, state, w);
            CHECK(world.them.hiddenCount == 0);  // kHidden never consulted
            CHECK(world.them.mons.size() == 6);  // phantom bench fills every slot
            sum += bot::search::evaluate(world, dex);
        }
        std::printf("sampled-world root eval mean: %.1f\n", sum / kWorlds);
        CHECK(std::abs(sum / kWorlds) < 130);  // ~0, not the old −111/−168 bias
    }

    // --- PP exhaustion is filtered at the SOURCE (predictSet/sampleMoveset),
    // so every consumer — the heuristics (unbreakableWall, sweepPenalty, the
    // tera gates) and both sim builders — sees it. The first cut filtered at 2
    // of ~10 consumers, and a Skarmory out of Roost stayed "unbreakable". ---
    {
        battle::ObservedPokemon obs;
        obs.species = "Skarmory";
        obs.details = "Skarmory, L80";
        obs.moves = {"roost", "bodypress"};
        const data::MoveData* roost = dex.move("roost");
        CHECK(roost != nullptr && roost->maxPp() > 0);
        const int maxPp = roost->maxPp();

        obs.moveUses = {maxPp - 1, 1};  // one click left
        auto p = battle::predictSet(obs, dex);
        CHECK(std::find(p.possibleMoves.begin(), p.possibleMoves.end(), "roost") !=
              p.possibleMoves.end());

        obs.moveUses = {maxPp, 1};  // exhausted
        p = battle::predictSet(obs, dex);
        CHECK(std::find(p.possibleMoves.begin(), p.possibleMoves.end(), "roost") ==
              p.possibleMoves.end());
        // Set membership is unchanged by exhaustion: only availability is.
        CHECK(std::find(obs.moves.begin(), obs.moves.end(), "roost") != obs.moves.end());
        // The sampled concrete set is filtered by the same source rule.
        std::mt19937 rng(7);
        for (int i = 0; i < 10; ++i) {
            const auto ms = battle::sampleMoveset(obs, dex, rng);
            CHECK(std::find(ms.begin(), ms.end(), "roost") == ms.end());
            CHECK(!ms.empty());
        }

        // Never-empty fallback: an unknown species with every revealed move
        // exhausted keeps its list — a mon out of everything Struggles, and an
        // empty moveset reads as harmless downstream.
        battle::ObservedPokemon ghost;
        ghost.species = "NotARealSpecies";
        ghost.details = "NotARealSpecies, L80";
        ghost.moves = {"roost"};
        ghost.moveUses = {maxPp};
        const auto pg = battle::predictSet(ghost, dex);
        CHECK(pg.possibleMoves == std::vector<std::string>{"roost"});

        // Pressure: clicks made into our Pressure cost a second PP for moves
        // aimed at us/our side (Body Press, Stealth Rock) — NOT for
        // self-targeted ones (Roost). The BattleState ledger records the
        // split; the dex decides which moves it applies to.
        const data::MoveData* bp = dex.move("bodypress");
        const data::MoveData* sr = dex.move("stealthrock");
        CHECK(bp != nullptr && sr != nullptr);
        CHECK(roost->targetsSelfOrAlly);
        CHECK(!bp->targetsSelfOrAlly);
        CHECK(!sr->targetsSelfOrAlly);  // foeSide: Pressure charges hazards
        const auto has = [](const battle::PredictedSet& ps, const char* id) {
            return std::find(ps.possibleMoves.begin(), ps.possibleMoves.end(), id) !=
                   ps.possibleMoves.end();
        };
        battle::ObservedPokemon pr;
        pr.species = "Skarmory";
        pr.details = "Skarmory, L80";
        pr.moves = {"roost", "bodypress"};
        // Roost: maxPp clicks all under Pressure still leaves it usable only
        // if uses < maxPp — the pressured count is NOT added for self-target.
        pr.moveUses = {maxPp - 1, bp->maxPp() / 2};
        pr.moveUsesPressured = {maxPp - 1, bp->maxPp() / 2};
        p = battle::predictSet(pr, dex);
        CHECK(has(p, "roost"));       // maxPp-1 real clicks: one left
        CHECK(!has(p, "bodypress"));  // half the clicks, all doubled: gone
        // Half the Body Press clicks doubled, minus one: still one PP left.
        pr.moveUses = {0, bp->maxPp() / 2};
        pr.moveUsesPressured = {0, bp->maxPp() / 2 - 1};
        p = battle::predictSet(pr, dex);
        CHECK(has(p, "bodypress"));
    }

    // --- Finish rule for MOVES: opponent under 15% and a damaging move's
    // expected*accuracy covers its HP -> every zero-damage click is vetoed,
    // regardless of theyCanKOUs (audit: Toxic Spikes into a 12.9% Drifblim
    // that then swept 6-0). Our mon is ASLEEP so the guaranteed-KO shortcut
    // stays out of the way and the decision flows through the search, whose
    // move list must contain ONLY the damaging row. ---
    {
        const battle::BattleState state = makeState(
            ">battle-gen9randombattle-16\n"
            "|player|p1|OurBot|169|\n"
            "|switch|p1a: Us|Garchomp, L80|100/100\n"
            "|switch|p2a: Foe|Blissey, L80|100/100\n"
            "|-damage|p2a: Foe|12/100\n");
        battle::Request req;
        req.moves.push_back({"stealthrock", 16, false});
        req.moves.push_back({"toxic", 16, false});
        req.moves.push_back({"dragonclaw", 16, false});
        req.team.push_back(
            makeSlot(dex, "Garchomp", 80, {"stealthrock", "toxic", "dragonclaw"}, 100, true));
        req.team[0].condition += " slp";  // dodge the gKO shortcut
        req.team.push_back(makeSlot(dex, "Corviknight", 80, {"bravebird", "roost"}, 100, false));
        bot::SmartAgent agent(dex, legacyGates());  // the fix35 finish rule (off since fix36)
        for (int i = 0; i < 5; ++i) {
            CHECK(agent.choose(req, state) == "move 3");
        }
    }

    // --- gKO gate: slower + KO-able back is a 0-for-1 donation (our move
    // never executes), so the shortcut must NOT fire; the search decides.
    // With Lava Plume as the only move it is still chosen — but via the
    // search, not the "guaranteed KO" fast path (s17 audit: 97% of slower
    // gKO turns never executed; 21% winrate in affected games). ---
    {
        const battle::BattleState state = makeState(
            ">battle-gen9randombattle-15\n"
            "|player|p1|OurBot|169|\n"
            "|switch|p1a: Us|Torkoal, L80|30/100\n"
            "|switch|p2a: Foe|Garchomp, L80|100/100\n"
            "|-damage|p2a: Foe|4/100\n");
        battle::Request req;
        req.moves.push_back({"lavaplume", 16, false});
        req.team.push_back(makeSlot(dex, "Torkoal", 80, {"lavaplume"}, 30, true));
        bot::SmartAgent agent(dex, legacyGates());
        CHECK(agent.choose(req, state) == "move 1");
        CHECK(agent.readout().stage != bot::Stage::GuaranteedKO);
    }

    // --- Sack memory: after ONE sack against the same enemy mon, the next
    // candidate must chip >= 15% or outspeed-and-threaten; otherwise the best
    // revenge candidate goes even if doomed (audit: 4 consecutive sacks fed 4
    // mons to one Salazzle). Gengar's only move is blanked by Ursaring's
    // Normal typing (chip 0), so after Torkoal is fed, Mienshao (revenge) must
    // go instead of Gengar. Mid-game near-even material (see the scored-sack
    // test above): the census must clear the 0.08 P(win) bar. ---
    {
        const std::string frame =
            ">battle-gen9randombattle-17\n"
            "|player|p1|OurBot|169|\n"
            "|switch|p1a: Us|Garchomp, L80|100/100\n"
            "|switch|p2a: Down1|Sylveon, L84|100/100\n"
            "|faint|p2a: Down1\n"
            "|switch|p2a: Down2|Skarmory, L84|100/100\n"
            "|faint|p2a: Down2\n"
            "|switch|p2a: Down3|Corviknight, L84|100/100\n"
            "|faint|p2a: Down3\n"
            "|switch|p2a: Bench|Dunsparce, L84|100/100\n"
            "|switch|p2a: Foe|Ursaring, L84|100/100\n"
            "|-boost|p2a: Foe|atk|6\n"
            "|-damage|p2a: Foe|60/100\n"
            "|move|p2a: Foe|Facade|p1a: Us\n"
            "|faint|p1a: Us\n"
            "|turn|10\n";
        const battle::BattleState state = makeState(frame);
        bot::SmartAgent agent(dex, handRules());

        battle::Request first;
        first.forceSwitch = true;
        first.team.push_back(makeSlot(dex, "Garchomp", 80, {"earthquake"}, 0, true));
        first.team.push_back(makeSlot(dex, "Torkoal", 80, {"lavaplume"}, 40, false));
        first.team.push_back(makeSlot(dex, "Gengar", 81, {"shadowball"}, 70, false));
        first.team.push_back(makeSlot(dex, "Mienshao", 80, {"closecombat"}, 20, false));
        CHECK(agent.choose(first, state) == "switch 2");  // Torkoal: lowest-HP chipper
        CHECK(agent.readout().stage == bot::Stage::Sack);

        battle::Request second;
        second.forceSwitch = true;
        second.team.push_back(makeSlot(dex, "Torkoal", 80, {"lavaplume"}, 0, true));
        second.team.push_back(makeSlot(dex, "Gengar", 81, {"shadowball"}, 70, false));
        second.team.push_back(makeSlot(dex, "Mienshao", 80, {"closecombat"}, 20, false));
        CHECK(agent.choose(second, state) == "switch 3");  // revenge, not another feed
        CHECK(agent.readout().stage == bot::Stage::SackRevenge);

        // A FRESH agent (no sack memory) would have fed Gengar instead.
        bot::SmartAgent fresh(dex, handRules());
        CHECK(fresh.choose(second, state) == "switch 2");
    }

    // --- Sack-chain cap: after TWO scored sacks fed to the SAME enemy
    // species, the scored-sack branch is disabled for the rest of the battle
    // and the survival-margin ranking holds instead (the one-sack earn bar
    // alone still fed 3-4 mons to one sweeper: S25 seq242 fed 3 to a 35%
    // Salamence, S26 g71 fed 3 to +2 Plusle). Torkoal then Slowbro are fed
    // (both earn: Lava Plume / Scald chip >= 15%); the THIRD forced switch
    // must NOT feed low-HP Heatran — the sack argmin — but hold with
    // Hippowdon, the best survival margin. ---
    {
        const std::string frame =
            ">battle-gen9randombattle-18\n"
            "|player|p1|OurBot|169|\n"
            "|switch|p1a: Us|Garchomp, L80|100/100\n"
            "|switch|p2a: Down1|Sylveon, L84|100/100\n"
            "|faint|p2a: Down1\n"
            "|switch|p2a: Down2|Skarmory, L84|100/100\n"
            "|faint|p2a: Down2\n"
            "|switch|p2a: Down3|Corviknight, L84|100/100\n"
            "|faint|p2a: Down3\n"
            "|switch|p2a: Bench|Dunsparce, L84|100/100\n"
            "|switch|p2a: Foe|Ursaring, L84|100/100\n"
            "|-boost|p2a: Foe|atk|6\n"
            "|-damage|p2a: Foe|60/100\n"
            "|move|p2a: Foe|Facade|p1a: Us\n"
            "|faint|p1a: Us\n"
            "|turn|10\n";
        const battle::BattleState state = makeState(frame);
        bot::SmartAgent agent(dex, handRules());

        battle::Request first;
        first.forceSwitch = true;
        first.team.push_back(makeSlot(dex, "Garchomp", 80, {"earthquake"}, 0, true));
        first.team.push_back(makeSlot(dex, "Torkoal", 80, {"lavaplume"}, 40, false));
        first.team.push_back(makeSlot(dex, "Slowbro", 80, {"scald"}, 80, false));
        first.team.push_back(makeSlot(dex, "Hippowdon", 80, {"earthquake"}, 95, false));
        CHECK(agent.choose(first, state) == "switch 2");  // sack 1: Torkoal
        CHECK(agent.readout().stage == bot::Stage::Sack);

        battle::Request second;
        second.forceSwitch = true;
        second.team.push_back(makeSlot(dex, "Torkoal", 80, {"lavaplume"}, 0, true));
        second.team.push_back(makeSlot(dex, "Slowbro", 80, {"scald"}, 80, false));
        second.team.push_back(makeSlot(dex, "Hippowdon", 80, {"earthquake"}, 95, false));
        CHECK(agent.choose(second, state) == "switch 2");  // sack 2: Slowbro earns
        CHECK(agent.readout().stage == bot::Stage::Sack);

        battle::Request third;
        third.forceSwitch = true;
        third.team.push_back(makeSlot(dex, "Slowbro", 80, {"scald"}, 0, true));
        third.team.push_back(makeSlot(dex, "Heatran", 80, {"lavaplume"}, 35, false));
        third.team.push_back(makeSlot(dex, "Hippowdon", 80, {"earthquake"}, 95, false));
        CHECK(agent.choose(third, state) == "switch 3");  // capped: hold, no feed
        CHECK(agent.readout().stage == bot::Stage::SwitchPick);

        // A FRESH agent (no sack memory) would have fed Heatran instead.
        bot::SmartAgent fresh18(dex, handRules());
        CHECK(fresh18.choose(third, state) == "switch 2");
        CHECK(fresh18.readout().stage == bot::Stage::Sack);
    }

    // --- teraFlipsDefense fires from the possible-move UNION, not just the
    // revealed moves (revealed-only was satisfiable on 9% of turns vs 39%):
    // an unrevealed Garchomp's union carries Earthquake, so a Fire-type can
    // justify tera Flying off it — while nothing in the union is super-
    // effective into a Water-type, so no flip is claimed there. ---
    {
        battle::ObservedPokemon chompObs;
        chompObs.species = "Garchomp";
        chompObs.details = "Garchomp, L80";  // NO revealed moves
        bot::SmartAgent agent(dex, 2);
        CHECK(agent.teraFlipsDefenseFor(chompObs, {"Fire"}, "Flying"));
        CHECK(!agent.teraFlipsDefenseFor(chompObs, {"Water"}, "Flying"));
    }

    // --- No-progress detector: three turns of the same move with opp HP not
    // falling and ours falling -> that move row is dropped from the evals
    // (an Illumise Roost loop and an Arboliva Leech loop took 10 mons across
    // 2 games while the repeated row kept winning the matrix). ---
    {
        const auto frameAt = [](int turn) {
            return ">battle-gen9randombattle-20\n"
                   "|player|p1|OurBot|169|\n"
                   "|switch|p1a: Us|Blissey, L80|100/100\n"
                   "|switch|p2a: Foe|Corviknight, L80|100/100\n"
                   "|move|p2a: Foe|Roost|p2a: Foe\n"
                   "|move|p1a: Us|Seismic Toss|p2a: Foe\n"
                   "|turn|" +
                   std::to_string(turn) + "\n";
        };
        const auto reqAt = [&](int hpPercent) {
            battle::Request req;
            req.moves.push_back({"seismictoss", 16, false});
            req.moves.push_back({"thunderwave", 16, false});
            req.team.push_back(
                makeSlot(dex, "Blissey", 80, {"seismictoss", "thunderwave"}, hpPercent, true));
            req.team.push_back(makeSlot(dex, "Garchomp", 80, {"earthquake"}, 100, false));
            return req;
        };
        bot::SmartAgent agent(dex, handRules());
        agent.choose(reqAt(90), makeState(frameAt(3)));  // record 1
        agent.choose(reqAt(70), makeState(frameAt(4)));  // record 2
        // Record 3 completes the pattern: same move 3x, opp HP flat, ours
        // falling — the seismictoss row must be gone from this decision.
        const std::string choice = agent.choose(reqAt(50), makeState(frameAt(5)));
        CHECK(choice != "move 1");
    }

    // --- Sack guards: never feed a mon 4x weak to the sweeper's revealed
    // STAB while an alternative exists, and a "chipper" must SURVIVE TO MOVE
    // (outspeed or live the arrival hit) to earn the feed. A +6 Weavile with
    // revealed Icicle Crash dooms everyone; Landorus-T (40%, 4x Ice-weak)
    // would be the old lowest-HP-chipper pick, but Dragapult (70%, not 4x,
    // outspeeds) must go instead. ---
    {
        const std::string frame =
            ">battle-gen9randombattle-21\n"
            "|player|p1|OurBot|169|\n"
            "|switch|p1a: Us|Garchomp, L80|100/100\n"
            "|switch|p2a: Down1|Sylveon, L84|100/100\n"
            "|faint|p2a: Down1\n"
            "|switch|p2a: Down2|Skarmory, L84|100/100\n"
            "|faint|p2a: Down2\n"
            "|switch|p2a: Down3|Blissey, L84|100/100\n"
            "|faint|p2a: Down3\n"
            "|switch|p2a: Bench|Dunsparce, L84|100/100\n"
            "|switch|p2a: Foe|Weavile, L80|100/100\n"
            "|-boost|p2a: Foe|atk|6\n"
            "|move|p2a: Foe|Icicle Crash|p1a: Us\n"
            "|faint|p1a: Us\n"
            "|turn|10\n";
        const battle::BattleState state = makeState(frame);
        battle::Request req;
        req.forceSwitch = true;
        req.team.push_back(makeSlot(dex, "Garchomp", 80, {"earthquake"}, 0, true));
        req.team.push_back(makeSlot(dex, "Dragapult", 80, {"dragondarts"}, 70, false));
        req.team.push_back(makeSlot(dex, "Landorus-Therian", 80, {"earthquake"}, 40, false));
        bot::SmartAgent agent(dex, handRules());
        for (int i = 0; i < 3; ++i) {
            bot::SmartAgent fresh(dex, handRules());  // fresh sack memory each try
            CHECK(fresh.choose(req, state) == "switch 2");
            CHECK(fresh.readout().stage == bot::Stage::Sack);
        }

        // Survive-to-move: slow Torkoal (40%, chips but dies before acting)
        // loses the chipper claim to Dragapult, which outspeeds and acts.
        battle::Request req2;
        req2.forceSwitch = true;
        req2.team.push_back(makeSlot(dex, "Garchomp", 80, {"earthquake"}, 0, true));
        req2.team.push_back(makeSlot(dex, "Dragapult", 80, {"dragondarts"}, 70, false));
        req2.team.push_back(makeSlot(dex, "Torkoal", 80, {"lavaplume"}, 40, false));
        for (int i = 0; i < 3; ++i) {
            bot::SmartAgent fresh(dex, handRules());
            CHECK(fresh.choose(req2, state) == "switch 2");
        }
    }

    // --- Hard-answer bonus: a candidate whose best attack covers >=90% of
    // their active's current HP AND that gets to act earns +70 and must
    // outrank a NON-answer with better raw economics. Corviknight at 30%
    // (288 max HP, bar = 0.9*30 = 27%): Slowbro's Seismic Toss is fixed 80 =
    // 27.8% — a hard answer (and NOT a revenge kill, < 30) — while Rotom-Wash
    // L76's Night Shade is fixed 76 = 26.4%, just under the bar, and Rotom
    // otherwise scores better (outspeeds +30, resists Brave Bird so its
    // threat exposure is far lower). Without the +70 Rotom ranks first. ---
    {
        const battle::BattleState state = makeState(
            ">battle-gen9randombattle-22\n"
            "|player|p1|OurBot|169|\n"
            "|switch|p1a: Us|Blissey, L80|100/100\n"
            "|switch|p2a: Foe|Corviknight, L80|30/100\n"
            "|move|p2a: Foe|Brave Bird|p1a: Us\n"
            "|faint|p1a: Us\n");
        battle::Request req;
        req.forceSwitch = true;
        req.team.push_back(makeSlot(dex, "Blissey", 80, {"seismictoss"}, 0, true));
        req.team.push_back(makeSlot(dex, "Slowbro", 80, {"seismictoss"}, 100, false));
        req.team.push_back(makeSlot(dex, "Rotom-Wash", 76, {"nightshade"}, 100, false));
        bot::SmartAgent agent(dex, 2);
        for (int i = 0; i < 5; ++i) {
            const std::string choice = agent.choose(req, state);
            if (choice != "switch 2") {
                std::printf("hard-answer picked %s (%s)\n", choice.c_str(),
                            agent.readout().reason.c_str());
            }
            CHECK(choice == "switch 2");
        }
    }

    // --- No-progress detector, flat-ourHp loops: the same move 3+ turns while
    // the opponent's HP never net-fell and (same mon) its BOOSTS rose must
    // trigger even though our HP never moved — a Magnezone clicked the same
    // move 13 turns while a Dunsparce Coiled to +6 behind full Roosts. ---
    {
        const auto frameAt = [](int turn, int boosts) {
            std::string f =
                ">battle-gen9randombattle-30\n"
                "|player|p1|OurBot|169|\n"
                "|switch|p1a: Us|Magnezone, L80|100/100\n"
                "|switch|p2a: Foe|Dunsparce, L84|100/100\n";
            for (int i = 0; i < boosts; ++i) f += "|-boost|p2a: Foe|atk|1\n";
            f += "|move|p1a: Us|Flash Cannon|p2a: Foe\n";
            f += "|turn|" + std::to_string(turn) + "\n";
            return f;
        };
        battle::Request req;
        req.moves.push_back({"flashcannon", 16, false});
        req.moves.push_back({"thunderbolt", 16, false});
        req.team.push_back(
            makeSlot(dex, "Magnezone", 80, {"flashcannon", "thunderbolt"}, 100, true));
        req.team.push_back(makeSlot(dex, "Garchomp", 80, {"earthquake"}, 100, false));
        bot::SmartAgent agent(dex, 2);
        agent.choose(req, makeState(frameAt(3, 1)));  // record 1: +1
        agent.choose(req, makeState(frameAt(4, 2)));  // record 2: +2
        // Record 3: same move 3x, opp HP flat, OUR HP flat, their boosts
        // rising — the flashcannon row must be gone from this decision.
        CHECK(agent.choose(req, makeState(frameAt(5, 3))) != "move 1");

        // Same shape with their HP RISING (they Roost back our chip) and no
        // boosts: also a loop, also triggers. The churned move must be the
        // NATURALLY-BEST row or the check is vacuous — Thunderbolt is the 2x
        // pick vs Corviknight (Flash Cannon is resisted and never chosen), so
        // only the detector dropping the row can move the choice off "move 2".
        const auto frameHp = [](int turn, int hp) {
            return ">battle-gen9randombattle-31\n"
                   "|player|p1|OurBot|169|\n"
                   "|switch|p1a: Us|Magnezone, L80|100/100\n"
                   "|switch|p2a: Foe|Corviknight, L80|100/100\n"
                   "|-damage|p2a: Foe|" +
                   std::to_string(hp) +
                   "/100\n"
                   "|move|p1a: Us|Thunderbolt|p2a: Foe\n"
                   "|turn|" +
                   std::to_string(turn) + "\n";
        };
        bot::SmartAgent agent2(dex, handRules());
        agent2.choose(req, makeState(frameHp(3, 60)));
        agent2.choose(req, makeState(frameHp(4, 80)));
        CHECK(agent2.choose(req, makeState(frameHp(5, 95))) != "move 2");
    }

    // --- gKO recovery hardening: a target whose possible-move UNION carries a
    // recovery move and that plausibly moves first heals BEFORE our slower
    // hit — the shortcut must require the KO to hold through the heal. The KO
    // move must be one NO plausible tera can blank, or the tera-blank veto
    // rejects it independently and the recovery gate goes untested (mutation-
    // verified: Fire into Corviknight's tera-Dragon possibility was already
    // vetoed). Seismic Toss qualifies: fixed 80 damage (~28% of an L80
    // Corviknight), typing-independent, so tera Dragon can't blank the KO at
    // 20% HP — only the +50 Roost gate can turn the shortcut off. ---
    {
        {  // Control: slow gKO vs a recovery-free union still fires.
            battle::Request req;
            req.moves.push_back({"lavaplume", 16, false});
            req.team.push_back(makeSlot(dex, "Torkoal", 80, {"lavaplume"}, 100, true));
            req.team.push_back(makeSlot(dex, "Blissey", 80, {"seismictoss"}, 100, false));
            const battle::BattleState state = makeState(
                ">battle-gen9randombattle-32\n"
                "|player|p1|OurBot|169|\n"
                "|switch|p1a: Us|Torkoal, L80|100/100\n"
                "|switch|p2a: Foe|Weavile, L80|100/100\n"
                "|-damage|p2a: Foe|20/100\n");
            bot::SmartAgent agent(dex, legacyGates());
            CHECK(agent.choose(req, state) == "move 1");
            CHECK(agent.readout().stage == bot::Stage::GuaranteedKO);
        }
        {  // Roost in the union + they move first: Seismic Toss covers 20%
           // but not 20+50 — no shortcut, the search prices it. (Slower
           // Blissey; Corviknight can't KO it back, so only the recovery
           // gate stands between this position and the shortcut.)
            battle::Request req;
            req.moves.push_back({"seismictoss", 16, false});
            req.team.push_back(makeSlot(dex, "Blissey", 80, {"seismictoss"}, 100, true));
            req.team.push_back(makeSlot(dex, "Garchomp", 80, {"earthquake"}, 100, false));
            const battle::BattleState state = makeState(
                ">battle-gen9randombattle-33\n"
                "|player|p1|OurBot|169|\n"
                "|switch|p1a: Us|Blissey, L80|100/100\n"
                "|switch|p2a: Foe|Corviknight, L80|100/100\n"
                "|-damage|p2a: Foe|20/100\n");
            bot::SmartAgent agent(dex, legacyGates());
            agent.choose(req, state);
            CHECK(agent.readout().stage != bot::Stage::GuaranteedKO);
        }
        {  // Wish is NOT immediate recovery: it lands the turn AFTER the
           // click, so it can never beat this turn's KO — a slow gKO into a
           // wish-only union (Alomomola: Flip Turn/Protect/Scald/Wish, no
           // same-turn heal) must still fire. Seismic Toss again: fixed 80
           // covers 10% of an L87 Alomomola but not 10+50, so putting Wish
           // into the immediate list is the only thing that can turn this
           // shortcut off (mutation target).
            battle::Request req;
            req.moves.push_back({"seismictoss", 16, false});
            req.team.push_back(makeSlot(dex, "Blissey", 80, {"seismictoss"}, 100, true));
            req.team.push_back(makeSlot(dex, "Garchomp", 80, {"earthquake"}, 100, false));
            const battle::BattleState state = makeState(
                ">battle-gen9randombattle-37\n"
                "|player|p1|OurBot|169|\n"
                "|switch|p1a: Us|Blissey, L80|100/100\n"
                "|switch|p2a: Foe|Alomomola, L87|100/100\n"
                "|-damage|p2a: Foe|10/100\n");
            bot::SmartAgent agent(dex, legacyGates());
            CHECK(agent.choose(req, state) == "move 1");
            CHECK(agent.readout().stage == bot::Stage::GuaranteedKO);
        }
    }

    // --- gKO Ditto hardening: a Ditto is a transformed copy of one of OUR
    // mons by the time we can act on it — every "guaranteed" number about it
    // is computed from the pre-transform blob. Never shortcut into it. ---
    {
        const battle::BattleState state = makeState(
            ">battle-gen9randombattle-34\n"
            "|player|p1|OurBot|169|\n"
            "|switch|p1a: Us|Garchomp, L80|100/100\n"
            "|switch|p2a: Foe|Ditto, L85|100/100\n"
            "|-damage|p2a: Foe|40/100\n");
        battle::Request req;
        req.moves.push_back({"earthquake", 16, false});
        req.team.push_back(makeSlot(dex, "Garchomp", 80, {"earthquake"}, 100, true));
        req.team.push_back(makeSlot(dex, "Blissey", 80, {"seismictoss"}, 100, false));
        bot::SmartAgent agent(dex, legacyGates());
        agent.choose(req, state);
        CHECK(agent.readout().stage != bot::Stage::GuaranteedKO);
    }

    // --- gKO accuracy hardening: when they can KO us back, a sub-100
    // accuracy "guaranteed" KO is a coin flip for the game (b15-class
    // whiffs) — 95-acc Air Slash must not shortcut, 100-acc Shadow Ball
    // still does. ---
    {
        const battle::BattleState state = makeState(
            ">battle-gen9randombattle-35\n"
            "|player|p1|OurBot|169|\n"
            "|switch|p1a: Us|Dragapult, L80|10/100\n"
            "|switch|p2a: Foe|Garchomp, L80|100/100\n"
            "|-damage|p2a: Foe|5/100\n");
        battle::Request reqAir;
        reqAir.moves.push_back({"airslash", 16, false});
        reqAir.team.push_back(makeSlot(dex, "Dragapult", 80, {"airslash"}, 10, true));
        reqAir.team.push_back(makeSlot(dex, "Blissey", 80, {"seismictoss"}, 100, false));
        bot::SmartAgent agent(dex, legacyGates());
        agent.choose(reqAir, state);
        CHECK(agent.readout().stage != bot::Stage::GuaranteedKO);

        battle::Request reqSB;
        reqSB.moves.push_back({"shadowball", 16, false});
        reqSB.team.push_back(makeSlot(dex, "Dragapult", 80, {"shadowball"}, 10, true));
        reqSB.team.push_back(makeSlot(dex, "Blissey", 80, {"seismictoss"}, 100, false));
        bot::SmartAgent agent2(dex, legacyGates());
        CHECK(agent2.choose(reqSB, state) == "move 1");
        CHECK(agent2.readout().stage == bot::Stage::GuaranteedKO);
    }

    // --- Sack breakability gate: when NO living mon's best chip per turn
    // beats the threat's per-turn recovery, sacking is pure donation into an
    // unbreakable wall (a 3v1 0.92-pwin game fed 4 mons into a Pain Split
    // wall) — hold with the best survival-margin candidate instead. A +6
    // Dunsparce (union Roost, 50/turn) dooms Blissey and Torkoal, whose best
    // chips are ~26%/~21%: hold. Add a Mienshao whose Close Combat chips
    // ~85% and the wall is breakable again: the normal sack policy runs. ---
    {
        const std::string frame =
            ">battle-gen9randombattle-36\n"
            "|player|p1|OurBot|169|\n"
            "|switch|p1a: Us|Garchomp, L80|100/100\n"
            "|switch|p2a: Down1|Sylveon, L84|100/100\n"
            "|faint|p2a: Down1\n"
            "|switch|p2a: Down2|Skarmory, L84|100/100\n"
            "|faint|p2a: Down2\n"
            "|switch|p2a: Down3|Corviknight, L84|100/100\n"
            "|faint|p2a: Down3\n"
            "|switch|p2a: Bench|Weavile, L80|100/100\n"
            "|switch|p2a: Foe|Dunsparce, L84|100/100\n"
            "|-boost|p2a: Foe|atk|6\n"
            "|move|p2a: Foe|Body Slam|p1a: Us\n"
            "|faint|p1a: Us\n"
            "|turn|10\n";
        const battle::BattleState state = makeState(frame);
        battle::Request req;
        req.forceSwitch = true;
        req.team.push_back(makeSlot(dex, "Garchomp", 80, {"earthquake"}, 0, true));
        req.team.push_back(makeSlot(dex, "Blissey", 80, {"seismictoss"}, 60, false));
        req.team.push_back(makeSlot(dex, "Torkoal", 80, {"lavaplume"}, 40, false));
        for (int i = 0; i < 3; ++i) {
            bot::SmartAgent fresh(dex, handRules());
            CHECK(fresh.choose(req, state).rfind("switch", 0) == 0);
            CHECK(fresh.readout().stage == bot::Stage::SackHold);
        }

        battle::Request breakable = req;
        breakable.team.push_back(makeSlot(dex, "Mienshao", 80, {"closecombat"}, 20, false));
        for (int i = 0; i < 3; ++i) {
            bot::SmartAgent fresh(dex, handRules());
            fresh.choose(breakable, state);
            CHECK(fresh.readout().stage == bot::Stage::Sack);
        }
    }

    // --- Decision logger writes valid JSONL: one decision line per choose()
    // with the position snapshot, one result line per battle. ---
    {
        namespace fs = std::filesystem;
        const fs::path logPath =
            fs::temp_directory_path() / ("showdown-decision-log-test-" + uniqueSuffix() + ".jsonl");
        std::error_code ec;
        fs::remove(logPath, ec);
        {
            bot::DecisionLog log(logPath.string());
            const battle::BattleState state = makeState(
                ">battle-gen9randombattle-18\n"
                "|player|p1|OurBot|169|\n"
                "|switch|p1a: Us|Garchomp, L80|100/100\n"
                "|switch|p2a: Foe|Blissey, L80|100/100\n"
                "|turn|3\n");
            battle::Request req;
            req.moves.push_back({"earthquake", 16, false});
            req.team.push_back(makeSlot(dex, "Garchomp", 80, {"earthquake"}, 100, true));
            req.team.push_back(makeSlot(dex, "Blissey", 80, {"seismictoss"}, 55, false));
            bot::DecisionReadout readout;
            readout.stage = bot::Stage::GuaranteedKO;
            readout.reason = "guaranteed KO";
            readout.v = 42.5;
            readout.d = -3.5;
            readout.teraProposed = true;
            readout.teraClause = "alreadyKO";
            readout.threatTypical = 12.5;
            readout.threatMax = 40.0;
            log.logDecision("battle-gen9randombattle-18", req, state, "move 1", readout);
            log.logResult("battle-gen9randombattle-18", "W");
        }
        std::ifstream in(logPath);
        std::string line;
        std::vector<nlohmann::json> lines;
        while (std::getline(in, line)) {
            if (line.empty()) continue;
            nlohmann::json j = nlohmann::json::parse(line, nullptr, false);
            CHECK(!j.is_discarded());  // every line is valid JSON
            lines.push_back(std::move(j));
        }
        CHECK(lines.size() == 2);
        if (lines.size() == 2) {
            const auto& d = lines[0];
            CHECK(d["type"] == "decision");
            CHECK(d["battle"] == "battle-gen9randombattle-18");
            CHECK(d["turn"] == 3);
            CHECK(d["our"]["species"] == "Garchomp");
            CHECK(d["our"]["hp"] == 100);
            CHECK(d["opp"]["species"] == "Blissey");
            CHECK(d["opp"]["hp"] == 100);
            CHECK(d["ourAlive"] == 2);
            CHECK(d["oppAlive"] == 6);  // 1 revealed alive + 5 hidden
            CHECK(d["hidden"] == 5);
            CHECK(d["choice"] == "move 1");
            CHECK(d["reason"] == "guaranteed KO");
            CHECK(d["v"] == 42.5);
            CHECK(d["d"] == -3.5);
            CHECK(d["ourTeraUsed"] == false);
            CHECK(d["oppTeraUsed"] == false);
            CHECK(d["teraProposed"] == true);
            CHECK(d["teraClause"] == "alreadyKO");
            CHECK(d["threatTypical"] == 12.5);
            CHECK(d["threatMax"] == 40.0);
            CHECK(d["hazards"].contains("our") && d["hazards"].contains("opp"));
            const auto& r = lines[1];
            CHECK(r["type"] == "result");
            CHECK(r["battle"] == "battle-gen9randombattle-18");
            CHECK(r["result"] == "W");
        }
        fs::remove(logPath, ec);
    }

    // --- Failed-move evidence: a row that produced |-fail|/|-immune| twice is
    // dropped for the rest of the battle. Mutation control: a fresh agent
    // seeing only ONE counted fail may still click the row. ---
    {
        const std::string base =
            ">battle-gen9randombattle-20\n"
            "|player|p1|OurBot|169|\n"
            "|switch|p1a: Us|Rotom-Heat, L84|100/100\n"
            "|switch|p2a: Foe|Garchomp, L80|100/100\n"
            "|turn|1\n";
        const std::string fail1 = "|move|p1a: Us|Will-O-Wisp|p2a: Foe\n|-fail|p1a: Us\n|turn|2\n";
        const std::string fail2 = "|move|p1a: Us|Will-O-Wisp|p2a: Foe\n|-fail|p1a: Us\n|turn|3\n";
        battle::Request req;
        req.moves.push_back({"willowisp", 16, false});
        req.moves.push_back({"splash", 16, false});
        req.team.push_back(makeSlot(dex, "Rotom-Heat", 84, {"willowisp", "splash"}, 100, true));

        bot::SmartAgent agent(dex, 2);
        agent.choose(req, makeState(base + fail1));  // fail #1 counted
        for (int i = 0; i < 5; ++i) {                // fail #2: row dropped now
            CHECK(agent.choose(req, makeState(base + fail1 + fail2)) == "move 2");
        }
        // (Mutation coverage: with the >=2 drop disabled, the checks above
        // fail — a one-fail "still allowed" control is deliberately absent
        // because maximin ties between Will-O-Wisp and Splash randomize.)
    }

    // --- Immunity fails are per-TARGET: |-immune| reports a property of the
    // mon in front of us (its typing or its ability), never of the move. Two
    // mispredicted Earthquakes into a Flying/Levitate switch-in used to kill
    // Earthquake for the whole battle — including against the grounded mon it
    // OHKOs (7% of 600 replays contain a same-move double-immune). ---
    {
        const std::string base =
            ">battle-gen9randombattle-22\n"
            "|player|p1|OurBot|169|\n"
            "|switch|p1a: Us|Garchomp, L80|100/100\n"
            "|switch|p2a: Air|Corviknight, L80|100/100\n"
            "|turn|1\n";
        const std::string immune1 =
            "|move|p1a: Us|Earthquake|p2a: Air\n|-immune|p2a: Air\n|turn|2\n";
        const std::string immune2 =
            "|move|p1a: Us|Earthquake|p2a: Air\n|-immune|p2a: Air\n|turn|3\n";
        battle::Request req;
        req.moves.push_back({"earthquake", 16, false});
        req.moves.push_back({"splash", 16, false});
        req.team.push_back(makeSlot(dex, "Garchomp", 80, {"earthquake", "splash"}, 100, true));

        bot::SmartAgent agent(dex, 2);
        agent.choose(req, makeState(base + immune1));  // immunity #1 counted
        for (int i = 0; i < 5; ++i) {                  // #2: vetoed against THIS target only
            CHECK(agent.choose(req, makeState(base + immune1 + immune2)) == "move 2");
        }
        // A GROUNDED target in front of us: the per-target key is clean and
        // Earthquake is usable again. Spread over SEVERAL turns on purpose —
        // repeating one turn number let the once-per-turn counting throttle
        // stop a phantom "earthquake|greattusk" at 1, so the old fixture
        // passed while the misattribution was happening under it. Its HP falls
        // as we hit it, which is also what keeps the separate net-zero
        // stalemate detector (3 flat-HP turns of one move) out of the way.
        bool pickedEq = false;
        for (int t = 4; t <= 8; ++t) {
            const battle::BattleState grounded = makeState(
                base + immune1 + immune2 +
                "|switch|p2a: Ground|Great Tusk, L77|100/100\n|-damage|p2a: "
                "Ground|" +
                std::to_string(100 - 10 * (t - 4)) + "/100\n|turn|" + std::to_string(t) + "\n");
            const std::string choice = agent.choose(req, grounded);
            if (t >= 6) pickedEq = pickedEq || choice == "move 1";
        }
        CHECK(pickedEq);
    }

    // --- Pivot between the |-immune| and our next request: the immunity is a
    // property of the mon that WAS in front of us, and their active can change
    // before we choose (U-turn, Eject Button, post-faint replacement). Keying
    // the counter off their active at choose() time charged the arrival — the
    // grounded mon the move OHKOs — and never learned the real culprit. ---
    {
        const std::string base =
            ">battle-gen9randombattle-23\n"
            "|player|p1|OurBot|169|\n"
            "|switch|p1a: Us|Garchomp, L80|100/100\n"
            "|switch|p2a: Air|Corviknight, L80|100/100\n"
            "|turn|1\n";
        // Immune, then the immune mon itself U-turns out before our request.
        const std::string pivot1 =
            "|move|p1a: Us|Earthquake|p2a: Air\n|-immune|p2a: Air\n"
            "|move|p2a: Air|U-turn|p1a: Us\n|-damage|p1a: Us|80/100\n"
            "|switch|p2a: Ground|Great Tusk, L77|100/100\n|turn|2\n";
        const std::string back = "|switch|p2a: Air|Corviknight, L80|100/100\n|turn|3\n";
        const std::string pivot2 =
            "|move|p1a: Us|Earthquake|p2a: Air\n|-immune|p2a: Air\n"
            "|move|p2a: Air|U-turn|p1a: Us\n|-damage|p1a: Us|60/100\n"
            "|switch|p2a: Ground|Great Tusk, L77|100/100\n|turn|4\n";
        battle::Request req;
        req.moves.push_back({"earthquake", 16, false});
        req.moves.push_back({"splash", 16, false});
        req.team.push_back(makeSlot(dex, "Garchomp", 80, {"earthquake", "splash"}, 100, true));

        bot::SmartAgent agent(dex, 2);
        agent.choose(req, makeState(base + pivot1));                  // charges Corviknight
        agent.choose(req, makeState(base + pivot1 + back + pivot2));  // ...and again
        // Two immunities vs Corviknight: the row is dead against IT. (Weak on
        // its own — a Ground move reads as 0 damage into a Flying mon whether
        // the row is vetoed or not; the load-bearing half is below.)
        const battle::BattleState theyReturn = makeState(
            base + pivot1 + back + pivot2 + "|switch|p2a: Air|Corviknight, L80|100/100\n|turn|5\n");
        for (int i = 0; i < 2; ++i) {
            CHECK(agent.choose(req, theyReturn) == "move 2");
        }
        // The mon that merely happened to be in front of us at those two
        // requests was never charged, however many turns we spend facing it.
        bool pickedEq = false;
        for (int t = 6; t <= 10; ++t) {
            const battle::BattleState tuskOut = makeState(
                base + pivot1 + back + pivot2 +
                "|switch|p2a: Ground|Great Tusk, L77|100/100\n|-damage|p2a: "
                "Ground|" +
                std::to_string(100 - 10 * (t - 6)) + "/100\n|turn|" + std::to_string(t) + "\n");
            const std::string choice = agent.choose(req, tuskOut);
            if (t >= 8) pickedEq = pickedEq || choice == "move 1";
        }
        CHECK(pickedEq);
    }

    // --- Protean/Libero root import: an opponent mon that entered the search
    // ALREADY retyped (a typechange we watched happen) must carry the typing
    // it reverts to when it leaves the field. applyMove fills baseTypes only
    // for the retypes the SEARCH itself fires, so without the import the
    // phantom single typing followed the mon onto the bench for the rest of
    // the search — and bench typing is live there (Stealth Rock multiplier,
    // Spikes grounding, Toxic Spikes absorption all read it). ---
    {
        const battle::BattleState state = makeState(
            ">battle-gen9randombattle-pt\n"
            "|player|p1|OurBot|169|\n"
            "|switch|p1a: Us|Garchomp, L80|100/100\n"
            "|switch|p2a: Foe|Greninja, L79|100/100\n"
            "|turn|1\n"
            "|move|p2a: Foe|Ice Beam|p1a: Us\n"
            "|-start|p2a: Foe|typechange|Ice|[from] ability: Protean\n"
            "|-damage|p1a: Us|70/100\n"
            "|turn|2\n");
        battle::Request req;
        req.moves.push_back({"earthquake", 16, false});
        req.team.push_back(makeSlot(dex, "Garchomp", 80, {"earthquake"}, 70, true));

        bot::SmartAgent agent(dex, 2);
        agent.choose(req, state);
        const bot::search::SimState root = agent.buildRootSim(req, state);
        const auto& them = root.them.mons;
        CHECK(them.size() == 1);
        const data::TypeList ice{"Ice"};
        CHECK(them[0].c.types == ice);                               // the live typing
        CHECK(them[0].c.proteanUsed);                                // the change is burned
        CHECK(them[0].baseTypes == dex.species("Greninja")->types);  // ...and revertible
    }

    // --- Sucker Punch: two -fails vs the SAME target veto it there; a new
    // target starts with a clean slate. ---
    {
        const std::string base =
            ">battle-gen9randombattle-21\n"
            "|player|p1|OurBot|169|\n"
            "|switch|p1a: Us|Kingambit, L76|100/100\n"
            "|switch|p2a: Foe|Slowking, L82|100/100\n"
            "|turn|1\n";
        const std::string fail1 = "|move|p1a: Us|Sucker Punch|p2a: Foe\n|-fail|p1a: Us\n|turn|2\n";
        const std::string fail2 = "|move|p1a: Us|Sucker Punch|p2a: Foe\n|-fail|p1a: Us\n|turn|3\n";
        battle::Request req;
        req.moves.push_back({"suckerpunch", 8, false});
        req.moves.push_back({"splash", 16, false});
        req.team.push_back(makeSlot(dex, "Kingambit", 76, {"suckerpunch", "splash"}, 100, true));

        bot::SmartAgent agent(dex, 2);
        agent.choose(req, makeState(base + fail1));
        for (int i = 0; i < 5; ++i) {
            CHECK(agent.choose(req, makeState(base + fail1 + fail2)) == "move 2");
        }
        // New target: the per-target key starts clean, the row is usable
        // again — it stands in the root sim's move list (the two rows tie in
        // value, so the pick itself is a coin flip; the claim is the row).
        const battle::BattleState fresh = makeState(
            base + fail1 + fail2 + "|switch|p2a: Other|Hydreigon, L79|100/100\n|turn|4\n");
        agent.choose(req, fresh);
        const bot::search::SimState root = agent.buildRootSim(req, fresh);
        const auto& active = root.us.mons[root.us.active];
        CHECK(active.moves.contains("suckerpunch"));
    }

    // --- Empty fail-target capture: their active fainted mid-turn before our
    // slower Sucker Punch resolved, so nobody was standing there at |-fail|
    // time and the capture is EMPTY. Falling back to their current active
    // charged the failure to the REPLACEMENT — a mon that had nothing to do
    // with it — and one real fail plus one phantom hit the 2-fail veto. ---
    {
        const std::string base =
            ">battle-gen9randombattle-21b\n"
            "|player|p1|OurBot|169|\n"
            "|switch|p1a: Us|Kingambit, L76|100/100\n"
            "|switch|p2a: Foe|Hydreigon, L79|100/100\n"
            "|turn|1\n";
        // A genuine fail against Hydreigon: one countable strike on its key.
        const std::string real = "|move|p1a: Us|Sucker Punch|p2a: Foe\n|-fail|p1a: Us\n|turn|2\n";
        // Their Slowking pivots in, blows itself up, and only THEN does our
        // Sucker Punch resolve into an empty slot; Hydreigon comes back after.
        const std::string phantom =
            "|switch|p2a: Other|Slowking, L82|100/100\n"
            "|move|p2a: Other|Explosion|p1a: Us\n"
            "|-damage|p1a: Us|60/100\n"
            "|-damage|p2a: Other|0 fnt\n|faint|p2a: Other\n"
            "|move|p1a: Us|Sucker Punch|p2a: Other\n|-fail|p1a: Us\n"
            "|switch|p2a: Foe|Hydreigon, L79|100/100\n"
            "|turn|3\n";
        battle::Request req;
        req.moves.push_back({"suckerpunch", 8, false});
        req.moves.push_back({"splash", 16, false});
        req.team.push_back(makeSlot(dex, "Kingambit", 76, {"suckerpunch", "splash"}, 60, true));

        const battle::BattleState afterReal = makeState(base + real);
        CHECK(afterReal.ourLastMoveFailTarget() == "Hydreigon");
        const battle::BattleState afterPhantom = makeState(base + real + phantom);
        CHECK(afterPhantom.ourLastMoveFailed());
        CHECK(afterPhantom.ourLastMoveFailTarget().empty());  // nobody to charge

        bot::SmartAgent agent(dex, 2);
        agent.choose(req, afterReal);
        bool pickedSucker = false;
        for (int i = 0; i < 5; ++i) {
            pickedSucker = pickedSucker || agent.choose(req, afterPhantom) == "move 1";
        }
        CHECK(pickedSucker);  // Hydreigon's key is still at ONE strike
    }

    // --- Observed unbreakable-wall trigger: their active's HP not net-
    // decreased over our last 3 ATTACKING turns => wall, regardless of the
    // predicted moveset (Floatzel's union has zero recovery, so only the
    // observed trigger can fire). Each record pairs a move with the HP seen
    // AFTER it resolved, so measuring 3 resolved attacks takes 4 records (the
    // extra one is the pre-window HP baseline); fewer must NOT trigger it. ---
    {
        const std::string base =
            ">battle-gen9randombattle-22\n"
            "|player|p1|OurBot|169|\n"
            "|switch|p1a: Us|Blissey, L80|100/100\n"
            "|switch|p2a: Foe|Floatzel, L86|100/100\n"
            "|turn|1\n";
        battle::Request req;
        req.moves.push_back({"seismictoss", 16, false});
        req.team.push_back(makeSlot(dex, "Blissey", 80, {"seismictoss"}, 100, true));

        bot::SmartAgent agent(dex, 2);
        std::string frame = base;
        for (int t = 2; t <= 5; ++t) {
            frame += "|move|p1a: Us|Seismic Toss|p2a: Foe\n|turn|" + std::to_string(t) + "\n";
            const battle::BattleState st = makeState(frame);
            if (t == 3 || t == 4) {  // <= 3 records: no 3-attack delta yet
                CHECK(!agent.unbreakableWall(*st.opponentActive(), req, st));
            }
            agent.choose(req, st);
        }
        const battle::BattleState st = makeState(frame);
        CHECK(agent.unbreakableWall(*st.opponentActive(), req, st));
    }

    // --- Drain-as-recovery: Misdreavus (union: Calm Mind / Draining Kiss /
    // Shadow Ball / Will-O-Wisp, no true recovery) becomes an unbreakable
    // wall for a sub-50% chipper only once it carries >=2 offensive stages. ---
    {
        const std::string base =
            ">battle-gen9randombattle-23\n"
            "|player|p1|OurBot|169|\n"
            "|switch|p1a: Us|Pikachu, L93|100/100\n"
            "|switch|p2a: Foe|Misdreavus, L90|100/100\n"
            "|turn|1\n";
        battle::Request req;
        req.moves.push_back({"shadowball", 16, false});
        req.team.push_back(makeSlot(dex, "Pikachu", 93, {"shadowball"}, 100, true));

        bot::SmartAgent agent(dex, 2);
        const battle::BattleState calm = makeState(base);
        CHECK(!agent.unbreakableWall(*calm.opponentActive(), req, calm));

        const battle::BattleState boosted = makeState(base + "|-boost|p2a: Foe|spa|2\n");
        CHECK(agent.unbreakableWall(*boosted.opponentActive(), req, boosted));
    }

    // --- Tera sweep denial: >=2 offensive stages AND census beats >=2 of our
    // remaining mons. Mutation controls: unboosted opponent, and a 1-mon team
    // (census can never reach 2). ---
    {
        const std::string base =
            ">battle-gen9randombattle-24\n"
            "|player|p1|OurBot|169|\n"
            "|switch|p1a: Us|Pikachu, L93|100/100\n"
            "|switch|p2a: Foe|Haxorus, L77|100/100\n";
        battle::Request req;
        req.teraType = "Water";
        req.team.push_back(makeSlot(dex, "Pikachu", 93, {"thunderbolt"}, 100, true));
        req.team.push_back(makeSlot(dex, "Weavile", 88, {"iceshard"}, 100, false));

        bot::SmartAgent agent(dex, 2);
        const battle::BattleState calm = makeState(base);
        CHECK(!agent.teraSweepDenial(*calm.opponentActive(), req, calm));

        const battle::BattleState boosted =
            makeState(base + "|-boost|p2a: Foe|atk|2\n|-boost|p2a: Foe|spe|2\n");
        CHECK(agent.teraSweepDenial(*boosted.opponentActive(), req, boosted));

        battle::Request solo;  // census cannot reach 2 beaten mons
        solo.teraType = "Water";
        solo.team.push_back(makeSlot(dex, "Pikachu", 93, {"thunderbolt"}, 100, true));
        CHECK(!agent.teraSweepDenial(*boosted.opponentActive(), solo, boosted));

        battle::Request noTera = req;  // no tera available -> never
        noTera.teraType = "";
        CHECK(!agent.teraSweepDenial(*boosted.opponentActive(), noTera, boosted));
    }

    // --- End-to-end: the sweepDenial clause actually SPENDS tera on the
    // chosen move row (trapped, so the final choice must be a move) even
    // though the search's own tera economics never proposed it. ---
    {
        const std::string base =
            ">battle-gen9randombattle-25\n"
            "|player|p1|OurBot|169|\n"
            "|switch|p1a: Us|Pikachu, L93|100/100\n"
            "|switch|p2a: Foe|Haxorus, L77|100/100\n"
            "|-boost|p2a: Foe|atk|2\n"
            "|-boost|p2a: Foe|spe|2\n"
            "|turn|2\n";
        battle::Request req;
        req.trapped = true;
        req.teraType = "Water";
        req.moves.push_back({"thunderbolt", 16, false});
        req.team.push_back(makeSlot(dex, "Pikachu", 93, {"thunderbolt"}, 100, true));
        req.team.push_back(makeSlot(dex, "Weavile", 88, {"iceshard"}, 100, false));

        bot::SmartAgent agent(dex, 2);
        const std::string choice = agent.choose(req, makeState(base));
        CHECK(choice.find("terastallize") != std::string::npos);
        CHECK(agent.readout().teraClause == "sweepDenial");
    }

    // --- Tera discipline clause chain: sweepDenial bypasses the gate, the
    // status suppression, and the benefit thresholds; alreadyKO outranks it;
    // the pre-existing clauses still fire in order. ---
    {
        bot::SmartAgent agent(dex, 2);
        const data::MoveData* twave = dex.move("thunderwave");
        const data::MoveData* tbolt = dex.move("thunderbolt");
        battle::calc::DamageEstimate none;
        battle::calc::DamageEstimate weak;
        weak.minPercent = 30;
        weak.maxPercent = 40;
        battle::calc::DamageEstimate kills;
        kills.minPercent = 120;
        kills.maxPercent = 130;

        CHECK(agent.teraDiscipline(*twave, none, none, 100, false, false,
                                   /*sweepDenial=*/true, /*gateBlocked=*/true));
        CHECK(agent.readout().teraClause == "sweepDenial");

        CHECK(!agent.teraDiscipline(*twave, none, none, 100, false, false, false, true));
        CHECK(agent.readout().teraClause == "gate");

        CHECK(!agent.teraDiscipline(*twave, none, none, 100, false, false, false, false));
        CHECK(agent.readout().teraClause == "status");

        CHECK(!agent.teraDiscipline(*tbolt, kills, kills, 100, false, false, true, false));
        CHECK(agent.readout().teraClause == "alreadyKO");

        CHECK(agent.teraDiscipline(*tbolt, weak, kills, 100, false, false, false, false));
        CHECK(agent.readout().teraClause == "convertsKO");

        CHECK(agent.teraDiscipline(*tbolt, weak, weak, 100, false, true, false, false));
        CHECK(agent.readout().teraClause == "breaks2HKO");

        CHECK(!agent.teraDiscipline(*tbolt, weak, weak, 100, false, false, false, false));
        CHECK(agent.readout().teraClause == "noBenefit");
    }

    // --- Endgame solver gate: with both sides down to <= 2 living mons and
    // EVERY opponent mon revealed, the MCTS agent must decide via the exact
    // solver ("endgame solve" decision) — but ONLY when the solve found a
    // winning/holding line. With hidden opponent slots, 3+ living mons on our
    // side, or a solved value that says we are LOSING, it must fall through to
    // the normal search unchanged. ---
    {
        // Their whole team revealed, five fainted, leaving one alive: a 1v1
        // endgame. Neither side has a guaranteed KO from the root, so no
        // gKO/priority shortcut answers before the solve.
        const char* deadFoes[5] = {"Heatran", "Toxapex", "Corviknight", "Azumarill", "Mienshao"};
        const auto endgameFrame = [&](const std::string& room, const std::string& ourMon,
                                      const std::string& theirLastMon) {
            std::string frame = ">battle-gen9randombattle-" + room + "\n|player|p1|OurBot|169|\n" +
                                "|switch|p1a: Us|" + ourMon + ", L80|100/100\n";
            for (int i = 0; i < 5; ++i) {
                const std::string nick = "p2a: D" + std::to_string(i);
                frame += "|switch|" + nick + "|" + deadFoes[i] + ", L80|100/100\n";
                frame += "|faint|" + nick + "\n";
            }
            return frame + "|switch|p2a: Foe|" + theirLastMon + ", L80|100/100\n";
        };

        // WINNING 1v1: our Garchomp out-races the wall (the search-side heal
        // race the solver exists for).
        const std::string frame = endgameFrame("eg", "Garchomp", "Blissey");
        battle::Request req;
        req.moves.push_back({"swordsdance", 16, false});
        req.moves.push_back({"earthquake", 16, false});
        req.team.push_back(makeSlot(dex, "Garchomp", 80, {"swordsdance", "earthquake"}, 100, true));

        {  // Qualifying, winning 1v1: the exact solver decides. Retried like
           // the other sampled-world checks — the two drawn worlds give the
           // wall a random item/moveset, and the odd Toxic draw genuinely
           // flips the race (the solve then correctly declines to preempt).
            const battle::BattleState state = makeState(frame);
            bool solverDecided = false;
            for (int i = 0; i < 5 && !solverDecided; ++i) {
                bot::SmartAgent agent(dex, 2, /*useMcts=*/true, /*searchTimeMs=*/400,
                                      /*sampleWorlds=*/2);
                const std::string choice = agent.choose(req, state);
                CHECK(choice.rfind("move", 0) == 0 || choice.rfind("switch", 0) == 0);
                solverDecided = bot::endgameStage(agent.readout().stage);
            }
            CHECK(solverDecided);
        }
        {  // LOSING 1v1 (Blissey cannot out-race Garchomp): the STOCHASTIC
           // solver owns true 1v1s and its values are honest probabilities,
           // so it DOES decide losing sheets too — the maximin row is the
           // best available gamble, and MCTS sampling noise from an exactly
           // solved position can only be worse. (The old never-preempt-a-loss
           // contract belonged to the chance-free solver, whose sub-0.5
           // sheets were EV artifacts; it still holds on the 2v2 path below.)
            battle::Request lostReq;
            lostReq.moves.push_back({"seismictoss", 16, false});
            lostReq.moves.push_back({"softboiled", 16, false});
            lostReq.team.push_back(
                makeSlot(dex, "Blissey", 80, {"seismictoss", "softboiled"}, 100, true));
            const battle::BattleState state =
                makeState(endgameFrame("eg-lost", "Blissey", "Garchomp"));
            // Under the search-first default the useless-heal veto is off, so
            // the Softboiled stall can outlast the solver's budget and fall to
            // the MCTS: this contract is the veto's.
            bot::SmartAgentOptions solverOpts = handRules();
            solverOpts.useMcts = true;
            solverOpts.searchTimeMs = 400;
            solverOpts.sampleWorlds = 2;
            bot::SmartAgent agent(dex, solverOpts);
            const std::string choice = agent.choose(lostReq, state);
            CHECK(!choice.empty());
            CHECK(bot::endgameStage(agent.readout().stage));
        }
        {  // LOSING 2v2 stays on the CHANCE-FREE solver, which may never
           // preempt toward a loss (its exact-looking 0s are usually
           // EV-smearing artifacts). GENUINE 2v2 required: fix25 moved
           // 2v1/1v2 into the stochastic solver (which rightly preempts on
           // losing sheets), so the old 2-ours-vs-1-theirs fixture became a
           // stochastic case whose outcome depended on solver timing — the
           // agent-test "flake" at this line was that stale premise.
            battle::Request lostReq;
            lostReq.moves.push_back({"seismictoss", 16, false});
            lostReq.moves.push_back({"softboiled", 16, false});
            lostReq.team.push_back(
                makeSlot(dex, "Blissey", 80, {"seismictoss", "softboiled"}, 100, true));
            lostReq.team.push_back(makeSlot(dex, "Chansey", 80, {"seismictoss"}, 100, false));
            std::string frame2 = ">battle-gen9randombattle-eg-lost2\n|player|p1|OurBot|169|\n";
            frame2 += "|switch|p1a: Us|Blissey, L80|100/100\n";
            for (int i = 0; i < 4; ++i) {
                const std::string nick = "p2a: D" + std::to_string(i);
                frame2 += "|switch|" + nick + "|" + std::string(deadFoes[i]) + ", L80|100/100\n";
                frame2 += "|faint|" + nick + "\n";
            }
            frame2 += "|switch|p2a: Foe2|Dragonite, L80|100/100\n";
            frame2 += "|switch|p2a: Foe|Garchomp, L80|100/100\n";
            const battle::BattleState state = makeState(frame2);
            bot::SmartAgent agent(dex, 2, /*useMcts=*/true, /*searchTimeMs=*/400,
                                  /*sampleWorlds=*/2);
            const std::string choice = agent.choose(lostReq, state);
            CHECK(!choice.empty());
            CHECK(!bot::endgameStage(agent.readout().stage));
        }
        {  // 3 living mons on OUR side: not endgame-small — normal search.
            battle::Request wideReq = req;
            wideReq.team.push_back(makeSlot(dex, "Slowbro", 80, {"scald"}, 100, false));
            wideReq.team.push_back(makeSlot(dex, "Torkoal", 80, {"lavaplume"}, 100, false));
            const battle::BattleState state = makeState(frame);
            bot::SmartAgent agent(dex, 2, /*useMcts=*/true, /*searchTimeMs=*/400,
                                  /*sampleWorlds=*/2);
            agent.choose(wideReq, state);
            CHECK(!bot::endgameStage(agent.readout().stage));
        }
        {  // Hidden opponent slots (only their active revealed): no exact
           // solve without full information — normal search.
            const battle::BattleState state = makeState(
                ">battle-gen9randombattle-eg2\n"
                "|player|p1|OurBot|169|\n"
                "|switch|p1a: Us|Garchomp, L80|100/100\n"
                "|switch|p2a: Foe|Blissey, L80|100/100\n");
            bot::SmartAgent agent(dex, 2, /*useMcts=*/true, /*searchTimeMs=*/400,
                                  /*sampleWorlds=*/2);
            agent.choose(req, state);
            CHECK(!bot::endgameStage(agent.readout().stage));
        }
    }

    // --- gate_solver_hidden (round 2): paired run #1 game 2672032604, turn
    // 22, our side, rebuilt from the replay. 2v2 with the opponent's second
    // mon UNREVEALED: our Mismagius 53/243 (faster, Leftovers, Tera Blast
    // set, tera Fighting unspent) vs a +2 SpA Hydrapple 151/312 (Leftovers,
    // Nasty Plot / Fickle Beam revealed; their tera already spent on a dead
    // Cramorant), Toxapex 150/216 (Regenerator, Leftovers) on our bench.
    // Both solvers were skipped (hiddenCount 1) and MCTS decided in its
    // saturated regime — every root row 0.014-0.020 — with the 100% mix on
    // "switch to Toxapex" over Shadow Ball by 0.020 vs 0.015: noise. Toxapex
    // took the +2 hit to 13% and died. With the flag ON the position is
    // endgame-small counting the hidden slot (2 ours, 1 + 1 theirs), so the
    // stochastic solver runs per sampled world (the phantom is the world's
    // draw) and its honest probabilities rank the real gamble: Shadow Ball.
    // With the flag OFF the decision is the shipped one (MCTS stage). ---
    {
        std::string frame = ">battle-gen9randombattle-hid22\n|player|p1|OurBot|169|\n";
        frame += "|switch|p1a: Us|Mismagius, L86|53/243\n";
        const char* deadHid[4] = {"Cramorant", "Hariyama", "Glaceon", "Slowking"};
        for (int i = 0; i < 4; ++i) {
            const std::string nick = "p2a: D" + std::to_string(i);
            frame += "|switch|" + nick + "|" + deadHid[i] + ", L84|100/100\n";
            if (i == 0) frame += "|-terastallize|" + nick + "|Ground\n";  // their tera: spent
            frame += "|faint|" + nick + "\n";
        }
        frame += "|switch|p2a: Foe|Hydrapple, L83|312/312\n";
        frame += "|move|p2a: Foe|Nasty Plot|p2a: Foe\n";
        frame += "|-boost|p2a: Foe|spa|2\n";
        frame += "|move|p2a: Foe|Fickle Beam|p1a: Us\n";
        frame += "|-damage|p2a: Foe|132/312\n";
        frame += "|-heal|p2a: Foe|151/312|[from] item: Leftovers\n";
        const battle::BattleState state = makeState(frame);
        CHECK(state.opponentTeam().size() == 5);  // one slot never revealed

        battle::Request hidReq;
        hidReq.moves.push_back({"nastyplot", 32, false});
        hidReq.moves.push_back({"shadowball", 24, false});
        hidReq.moves.push_back({"substitute", 16, false});
        hidReq.moves.push_back({"terablast", 16, false});
        hidReq.teraType = "Fighting";
        hidReq.team.push_back(makeSlot(dex, "Mismagius", 86,
                                       {"nastyplot", "shadowball", "substitute", "terablast"}, 22,
                                       true));
        hidReq.team.back().item = "leftovers";
        hidReq.team.back().ability = "levitate";
        hidReq.team.back().teraType = "Fighting";
        hidReq.team.push_back(
            makeSlot(dex, "Toxapex", 82, {"haze", "liquidation", "recover", "toxic"}, 69, false));
        hidReq.team.back().item = "leftovers";
        hidReq.team.back().ability = "regenerator";

        const auto decide = [&](bool flag, unsigned seed) {
            bot::SmartAgentOptions ao;
            ao.useMcts = true;
            ao.sampleWorlds = 2;
            ao.searchIterations = 300;  // deterministic under the seed
            ao.searchThreads = 1;
            ao.seed = seed;
            ao.gates.solverHidden = flag;
            bot::SmartAgent agent(dex, ao);
            const std::string choice = agent.choose(hidReq, state);
            return std::make_pair(choice, agent.readout());
        };
        {  // Flag OFF: the shipped path — no solver with a hidden slot.
            const auto [choice, ro] = decide(false, 11u);
            CHECK(!bot::endgameStage(ro.stage));
            CHECK(ro.stage == bot::Stage::Mcts);
        }
        {  // Flag ON: the stochastic solver decides, and picks a move —
           // Shadow Ball — in every sampled phantom world (three seeds).
            for (unsigned seed : {11u, 12u, 13u}) {
                const auto [choice, ro] = decide(true, seed);
                CHECK(ro.stage == bot::Stage::Endgame1v1);
                CHECK(choice.rfind("move 2", 0) == 0);  // Shadow Ball is request slot 2
                CHECK(ro.chosenKey == "mshadowball");
            }
        }
    }

    // --- Endgame sheet tie-break: rows are aggregated into a std::map keyed
    // "m<move>" / "s<index>", and "m" sorts before "s" — so on an all-equal
    // sheet (an all-0.0 one especially) a move silently always beat a switch.
    // Ties must be broken by the heuristic eval of the position the row leads
    // to instead. Rows are handed over in that same map order, move first. ---
    {
        bot::search::SimState sim;
        // Our active is doomed material the evaluator hates keeping in; the
        // bench mon is a healthy wall, so the switch row evaluates higher.
        bot::search::SimMon hurt = makeSimMon(dex, "Magikarp", 80, {"splash"});
        hurt.c.hpPercent = 4;
        sim.us.mons.push_back(hurt);
        sim.us.mons.push_back(makeSimMon(dex, "Corviknight", 80, {"bravebird", "roost"}));
        sim.them.mons.push_back(makeSimMon(dex, "Garchomp", 80, {"earthquake"}));

        const bot::search::Action move{bot::search::Action::Move, "splash", 0, false};
        const bot::search::Action swap{bot::search::Action::Switch, "", 1, false};
        const bot::search::Action noop{bot::search::Action::Move, "", 0, false};
        const double moveEval =
            bot::search::evaluate(bot::search::simulateTurn(sim, move, noop, dex), dex);
        const double swapEval =
            bot::search::evaluate(bot::search::simulateTurn(sim, swap, noop, dex), dex);
        CHECK(swapEval > moveEval);  // the fixture actually separates the rows

        // Exactly tied sums, move row first (map order). The eval must decide.
        using Row = std::pair<bot::search::Action, double>;
        const std::vector<Row> tied{{move, 0.0}, {swap, 0.0}};
        CHECK(bot::SmartAgent::pickEndgameRow(tied, sim, dex, /*onlyMoves=*/false) == 1);
        const std::vector<Row> tiedHigh{{move, 1.7}, {swap, 1.7}};
        CHECK(bot::SmartAgent::pickEndgameRow(tiedHigh, sim, dex, /*onlyMoves=*/false) == 1);
        // A strictly better sum still wins outright — the tie-break must not
        // override a real value difference.
        const std::vector<Row> untied{{move, 1.0}, {swap, 0.4}};
        CHECK(bot::SmartAgent::pickEndgameRow(untied, sim, dex, /*onlyMoves=*/false) == 0);
        // onlyMoves keeps the switch row out of the anti-churn best-move slot.
        CHECK(bot::SmartAgent::pickEndgameRow(tied, sim, dex, /*onlyMoves=*/true) == 0);
        CHECK(bot::SmartAgent::pickEndgameRow({}, sim, dex, /*onlyMoves=*/false) == -1);
    }

    // ======================================================================
    // Audit 2026-08-26: decision-pipeline guards and the opponent model.
    // ======================================================================

    // --- Focus Sash is a defensive item candidate: a full-HP mon whose roles
    // carry one is never a "guaranteed KO" (14 randbats sets do; the shortcut
    // walked into a 1-HP survivor and gave the turn away). Dugtrio's tera is
    // already spent (Ground, in both its roles) so the separate tera-blank
    // veto cannot mask the sash one; +2 Atk makes the KO otherwise certain. ---
    {
        const battle::BattleState state = makeState(
            ">battle-gen9randombattle-sash"
            "\n"
            "|player|p1|OurBot|169|"
            "\n"
            "|switch|p1a: Us|Garchomp, L80|100/100"
            "\n"
            "|switch|p2a: Foe|Dugtrio, L84|100/100"
            "\n"
            "|-terastallize|p2a: Foe|Ground"
            "\n"
            "|-boost|p1a: Us|atk|2"
            "\n"
            "|turn|1"
            "\n");
        battle::Request req;
        req.moves.push_back({"earthquake", 16, false});
        req.moves.push_back({"protect", 16, false});
        req.team.push_back(makeSlot(dex, "Garchomp", 80, {"earthquake", "protect"}, 100, true));
        req.team.push_back(makeSlot(dex, "Blissey", 80, {"softboiled"}, 100, false));
        bot::SmartAgent agent(dex, legacyGates());
        agent.choose(req, state);
        CHECK(agent.readout().stage != bot::Stage::GuaranteedKO);
        // Same target at 90%: no sash can save it, the shortcut fires.
        const battle::BattleState chipped = makeState(
            ">battle-gen9randombattle-sash2"
            "\n"
            "|player|p1|OurBot|169|"
            "\n"
            "|switch|p1a: Us|Garchomp, L80|100/100"
            "\n"
            "|switch|p2a: Foe|Dugtrio, L84|100/100"
            "\n"
            "|-terastallize|p2a: Foe|Ground"
            "\n"
            "|-boost|p1a: Us|atk|2"
            "\n"
            "|-damage|p2a: Foe|90/100"
            "\n"
            "|turn|1"
            "\n");
        bot::SmartAgent agent2(dex, legacyGates());
        agent2.choose(req, chipped);
        CHECK(agent2.readout().stage == bot::Stage::GuaranteedKO);
    }

    // --- Priority finisher: never while asleep (a 45% act chance is no
    // finisher), never through a Substitute, and never when their lethal
    // priority beats ours. Great Tusk: faster, Water-weak, no priority. ---
    {
        const std::string base =
            ">battle-gen9randombattle-fin"
            "\n"
            "|player|p1|OurBot|169|"
            "\n"
            "|switch|p1a: Us|Azumarill, L80|100/100"
            "\n"
            "|switch|p2a: Foe|Great Tusk, L77|100/100"
            "\n"
            "|-damage|p1a: Us|10/100"
            "\n"
            "|-damage|p2a: Foe|10/100"
            "\n";
        battle::Request req;
        req.moves.push_back({"aquajet", 32, false});
        req.moves.push_back({"playrough", 16, false});
        req.team.push_back(makeSlot(dex, "Azumarill", 80, {"aquajet", "playrough"}, 10, true));
        req.team.push_back(makeSlot(dex, "Blissey", 80, {"softboiled"}, 100, false));
        bot::SmartAgent awake(dex, handRules());
        awake.choose(req, makeState(base + "|turn|1"
                                           "\n"));
        CHECK(awake.readout().stage == bot::Stage::PriorityFinisher);
        // Our own status rides on the request slot's condition, not the log.
        battle::Request sleeping = req;
        sleeping.team[0].condition += " slp";
        bot::SmartAgent asleep(dex, handRules());
        asleep.choose(sleeping, makeState(base + "|turn|1"
                                                 "\n"));
        CHECK(asleep.readout().stage != bot::Stage::PriorityFinisher);
        bot::SmartAgent subbed(dex, handRules());
        subbed.choose(req, makeState(base + "|-start|p2a: Foe|Substitute"
                                            "\n"
                                            "|turn|1"
                                            "\n"));
        CHECK(subbed.readout().stage != bot::Stage::PriorityFinisher);
        // Their revealed +2 Extreme Speed KOs us first: our +1 is no finisher
        // (Arcanine is Water-weak too — without the priority rule it fires).
        const battle::BattleState espeed = makeState(
            ">battle-gen9randombattle-fin2"
            "\n"
            "|player|p1|OurBot|169|"
            "\n"
            "|switch|p1a: Us|Azumarill, L80|100/100"
            "\n"
            "|switch|p2a: Foe|Arcanine, L84|100/100"
            "\n"
            "|move|p2a: Foe|Extreme Speed|p1a: Us"
            "\n"
            "|-damage|p1a: Us|10/100"
            "\n"
            "|-damage|p2a: Foe|10/100"
            "\n"
            "|turn|2"
            "\n");
        bot::SmartAgent outsped(dex, 2);
        outsped.choose(req, espeed);
        CHECK(outsped.readout().stage != bot::Stage::PriorityFinisher);
    }

    // --- Trapped: switch rows never enter the tree (the root sim vetoes the
    // bench), and a trapped mon with one usable move is forced outright. ---
    {
        const battle::BattleState state = makeState(
            ">battle-gen9randombattle-trap"
            "\n"
            "|player|p1|OurBot|169|"
            "\n"
            "|switch|p1a: Us|Blissey, L80|100/100"
            "\n"
            "|switch|p2a: Foe|Dugtrio, L80|100/100"
            "\n"
            "|turn|1"
            "\n");
        battle::Request req;
        req.trapped = true;
        req.moves.push_back({"seismictoss", 32, false});
        req.moves.push_back({"softboiled", 16, false});
        req.team.push_back(makeSlot(dex, "Blissey", 80, {"seismictoss", "softboiled"}, 100, true));
        req.team.push_back(makeSlot(dex, "Garchomp", 80, {"earthquake"}, 100, false));
        bot::SmartAgent agent(dex, 2);
        const std::string choice = agent.choose(req, state);
        CHECK(choice.rfind("move", 0) == 0);
        // What the root position carries over from the log and the request.
        {
            battle::Request r = req;
            r.trapped = false;
            r.forceSwitch = true;
            r.team[1] = makeSlot(dex, "Annihilape", 80, {"ragefist"}, 91, false);
            const std::string head = ">battle-gen9randombattle-roots\n|player|p1|OurBot|169|\n";
            const battle::BattleState st = makeState(
                head + "|switch|p1a: Annihilape|Annihilape, L80|100/100\n"
                       "|switch|p2a: Foe|Mimikyu, L80|100/100\n|turn|1\n"
                       "|-damage|p1a: Annihilape|91/100\n|-damage|p2a: Foe|91/100|[from] item: "
                       "Life Orb\n|switch|p1a: Us|Blissey, L80|100/100\n|turn|2\n");
            bot::search::SimState sim = agent.buildRootSim(r, st);
            // A forced switch does not mean the tera is gone.
            CHECK(sim.us.teraAvailable && !sim.us.teraUsed);
            CHECK(sim.us.mons[1].c.timesAttacked == 1);
            CHECK(!sim.them.mons[0].c.disguiseBusted);  // chipped, not hit
            const battle::BattleState busted = makeState(
                head + "|switch|p1a: Us|Blissey, L80|100/100\n"
                       "|switch|p2a: Foe|Mimikyu, L80|100/100\n|turn|1\n"
                       "|-terastallize|p1a: Us|Fairy\n"
                       "|detailschange|p2a: Foe|Mimikyu-Busted, L80\n"
                       "|-activate|p2a: Foe|move: Magma Storm|[of] p1a: Us\n|turn|2\n");
            sim = agent.buildRootSim(r, busted);
            CHECK(!sim.us.teraAvailable && sim.us.teraUsed);
            CHECK(sim.them.mons[0].c.disguiseBusted);
            CHECK(sim.them.mons[0].partialTrapTurns == 4 && sim.them.mons[0].partialTrapBy == 0);
        }
        // Trapped: the bench row is vetoed at the root (readout, not SimMon).
        CHECK(agent.readout().vetoedSwitches == std::vector<size_t>{1});
        battle::Request one = req;
        one.moves = {{"seismictoss", 32, false}};
        bot::SmartAgent forced(dex, 2);
        CHECK(forced.choose(one, state) == "move 1");
        CHECK(forced.readout().stage == bot::Stage::Forced);
    }

    // --- Sucker Punch is no revenge coverage: it fails into the status click
    // a setup mon makes with its free turn. ---
    {
        const battle::BattleState state = makeState(
            ">battle-gen9randombattle-rev"
            "\n"
            "|player|p1|OurBot|169|"
            "\n"
            "|switch|p1a: Us|Blissey, L80|100/100"
            "\n"
            "|switch|p2a: Foe|Volcarona, L80|100/100"
            "\n"
            "|-damage|p2a: Foe|20/100"
            "\n"
            "|turn|1"
            "\n");
        const battle::TeamSlot kingambit =
            makeSlot(dex, "Kingambit", 76, {"suckerpunch"}, 100, false);
        bot::SmartAgent agent(dex, 2);
        // The priority tier (45) is closed to it; the bulk tier may still apply.
        CHECK(agent.revengeBonus(kingambit, *state.opponentActive(), state) != 45);
        const battle::TeamSlot jet = makeSlot(dex, "Azumarill", 80, {"aquajet"}, 100, false);
        CHECK(agent.revengeBonus(jet, *state.opponentActive(), state) == 45);
    }

    // --- Root imports of the new simulator counters: Choice lock, turns on
    // the field, Trick Room, a popped Booster Energy. ---
    {
        const battle::BattleState state = makeState(
            ">battle-gen9randombattle-imp"
            "\n"
            "|player|p1|OurBot|169|"
            "\n"
            "|switch|p1a: Us|Blissey, L80|100/100"
            "\n"
            "|switch|p2a: Foe|Great Tusk, L77|100/100"
            "\n"
            "|-enditem|p2a: Foe|Booster Energy"
            "\n"
            "|-ability|p2a: Foe|Protosynthesis"
            "\n"
            "|turn|1"
            "\n"
            "|move|p2a: Foe|Headlong Rush|p1a: Us"
            "\n"
            "|-damage|p1a: Us|60/100"
            "\n"
            "|-fieldstart|move: Trick Room|[of] p1a: Us"
            "\n"
            "|turn|2"
            "\n"
            "|move|p2a: Foe|Headlong Rush|p1a: Us"
            "\n"
            "|-damage|p1a: Us|30/100"
            "\n"
            "|turn|3"
            "\n");
        battle::Request req;
        req.moves.push_back({"seismictoss", 32, false});
        req.moves.push_back({"softboiled", 16, false});
        req.team.push_back(makeSlot(dex, "Blissey", 80, {"seismictoss", "softboiled"}, 30, true));
        req.team.push_back(makeSlot(dex, "Garchomp", 80, {"earthquake"}, 100, false));
        bot::SmartAgent agent(dex, 2);
        agent.choose(req, state);
        const bot::search::SimState sim = agent.buildRootSim(req, state);
        CHECK(sim.trickRoomTurns > 0);
        CHECK(sim.them.mons.size() == 1);
        if (!sim.them.mons.empty()) {
            CHECK(sim.them.mons[0].c.boosterActivated);
            CHECK(sim.them.mons[0].c.itemGone);
            CHECK(sim.them.mons[0].turnsOnField == sim.themStayStreak + 1);
        }
        CHECK(!sim.us.mons.empty() && sim.us.mons[0].turnsOnField >= 1);
        // A revealed Choice item + a last move = a lock in every world.
        const battle::BattleState locked = makeState(
            ">battle-gen9randombattle-lock"
            "\n"
            "|player|p1|OurBot|169|"
            "\n"
            "|switch|p1a: Us|Blissey, L80|100/100"
            "\n"
            "|switch|p2a: Foe|Gengar, L81|100/100"
            "\n"
            "|-item|p2a: Foe|Choice Specs"
            "\n"
            "|turn|1"
            "\n"
            "|move|p2a: Foe|Shadow Ball|p1a: Us"
            "\n"
            "|turn|2"
            "\n");
        bot::SmartAgent agent2(dex, 2);
        agent2.choose(req, locked);
        const bot::search::SimState root2 = agent2.buildRootSim(req, locked);
        const auto& them = root2.them.mons;
        CHECK(!them.empty() && them[0].choiceLock == "shadowball");
    }

    // --- hazardEntryCost reads the CURRENT typing and the sim's numbers: a
    // terastallized-Flying bench mon floats over Spikes. ---
    {
        const battle::BattleState state = makeState(
            ">battle-gen9randombattle-haz"
            "\n"
            "|player|p1|OurBot|169|"
            "\n"
            "|switch|p1a: Us|Blissey, L80|100/100"
            "\n"
            "|switch|p2a: Foe|Garchomp, L80|100/100"
            "\n"
            "|-sidestart|p1: OurBot|Spikes"
            "\n"
            "|-sidestart|p1: OurBot|Spikes"
            "\n"
            "|-sidestart|p1: OurBot|Spikes"
            "\n"
            "|turn|1"
            "\n");
        battle::Request req;
        req.moves.push_back({"seismictoss", 32, false});
        req.team.push_back(makeSlot(dex, "Blissey", 80, {"seismictoss"}, 100, true));
        battle::TeamSlot chomp = makeSlot(dex, "Garchomp", 80, {"earthquake"}, 100, false);
        req.team.push_back(chomp);
        battle::TeamSlot flying = chomp;
        flying.terastallized = true;
        flying.teraType = "Flying";
        req.team.push_back(flying);
        bot::SmartAgent agent(dex, 2);
        // pickSwitch is private; the switch pick itself shows the cost: the
        // tera-Flying copy is a strictly better arrival than the grounded one.
        battle::Request forced = req;
        forced.forceSwitch = true;
        forced.team[0] = makeSlot(dex, "Blissey", 80, {"seismictoss"}, 0, true);
        CHECK(agent.choose(forced, state) == "switch 3");
    }

    // --- The one setup definition: the generator's SETUP list, not "any
    // positive self-boost" (Rapid Spin's +1 Spe now lives in selfBoostSum). ---
    {
        CHECK(!bot::search::isSetupMoveId("rapidspin"));
        CHECK(dex.move("rapidspin")->selfBoostSum == 1);
        CHECK(bot::search::isSetupMoveId("swordsdance") &&
              bot::search::isSetupMoveId("bellydrum") && bot::search::isSetupMoveId("curse") &&
              bot::search::isSetupMoveId("flamecharge"));
        CHECK(!bot::search::isSetupMoveId("superpower"));
        CHECK(bot::search::isGeneratorRecoveryId("roost") &&
              !bot::search::isGeneratorRecoveryId("rest") &&
              !bot::search::isGeneratorRecoveryId("gigadrain") &&
              !bot::search::isGeneratorRecoveryId("wish"));
    }

    // --- Opponent model: item evidence for role filtering is the ORIGINAL
    // item, not a Tricked-in one; a Bulky role no longer forces a drain move
    // as "recovery"; the species prior is per family. ---
    {
        // Gengar (Wallbreaker: Choice Specs / Life Orb; Fast Attacker: Life
        // Orb) Tricked us its Specs and now holds our Leftovers.
        battle::ObservedPokemon gengar;
        gengar.species = "Gengar";
        gengar.details = "Gengar, L81";
        gengar.moves = {"shadowball"};  // in both roles: only the item decides
        gengar.item = "leftovers";
        gengar.itemSwapped = true;
        gengar.originalItem = "choicespecs";
        const battle::PredictedSet p = battle::predictSet(gengar, dex);
        CHECK(contains(p.possibleMoves, "shadowball"));  // the Wallbreaker role fits
        CHECK(!contains(p.possibleMoves, "encore"));     // the Life Orb-only role does not
        battle::ObservedPokemon noEvidence = gengar;
        noEvidence.originalItem.clear();  // swapped, original never seen
        const battle::PredictedSet q = battle::predictSet(noEvidence, dex);
        CHECK(contains(q.possibleMoves, "shadowball"));  // roles are NOT collapsed

        // Amoonguss: the generator gives Giga Drain to EVERY set (100% of
        // 30k-team samples — it is the only Grass STAB and Bulky Support's
        // recovery rule never fires; a Bulky Attacker pool is exactly 4).
        // The pre-port sampler could omit it.
        battle::ObservedPokemon amoonguss;
        amoonguss.species = "Amoonguss";
        amoonguss.details = "Amoonguss, L82";
        std::mt19937 rng(11);
        bool withoutDrain = false;
        for (int i = 0; i < 60 && !withoutDrain; ++i) {
            const auto ms = battle::sampleMoveset(amoonguss, dex, rng);
            withoutDrain = !contains(ms, "gigadrain");
        }
        CHECK(!withoutDrain);

        // A joint role draw: the item and ability come from the same role as
        // the moves. Gengar's Encore (Fast Attacker) never pairs with Specs.
        battle::ObservedPokemon fresh;
        fresh.species = "Gengar";
        fresh.details = "Gengar, L81";
        for (int i = 0; i < 40; ++i) {
            const battle::SampledRevealed r = battle::sampleRevealedSet(fresh, dex, rng);
            if (contains(r.moves, "encore")) CHECK(r.item != "choicespecs");
        }

        // Family prior: Arceus (18 formes) is one family among ~420, so it
        // lands in far fewer hidden slots than its 18/509 forme share.
        std::vector<battle::ObservedPokemon> none;
        int arceus = 0, total = 0;
        for (int i = 0; i < 300; ++i) {
            for (const auto& hm : battle::sampleHiddenTeam(none, 5, dex, rng)) {
                ++total;
                if (hm.species.rfind("Arceus", 0) == 0) ++arceus;
            }
        }
        CHECK(total > 1000);
        CHECK(arceus < total * 0.012);  // was ~3.5%; expected ~0.24%
    }

    // --- Zoroark world only when a Zoroark set fits the active's reveals:
    // an Earthquake user is provably not a Zoroark. ---
    {
        const std::string base =
            ">battle-gen9randombattle-zoro"
            "\n"
            "|player|p1|OurBot|169|"
            "\n"
            "|switch|p1a: Us|Blissey, L80|100/100"
            "\n";
        battle::Request req;
        req.moves.push_back({"seismictoss", 32, false});
        req.team.push_back(makeSlot(dex, "Blissey", 80, {"seismictoss"}, 100, true));
        bot::SmartAgent agent(dex, 2, true, 200, 2);
        const battle::BattleState eq = makeState(base +
                                                 "|switch|p2a: Foe|Great Tusk, L77|100/100"
                                                 "\n"
                                                 "|turn|1"
                                                 "\n"
                                                 "|move|p2a: Foe|Earthquake|p1a: Us"
                                                 "\n"
                                                 "|turn|2"
                                                 "\n");
        agent.choose(req, eq);
        const bot::search::SimState zw = agent.sampleWorld(agent.buildRootSim(req, eq), eq, 1);
        CHECK(zw.them.mons[zw.them.active].c.species == "Great Tusk");
        const battle::BattleState fb = makeState(base +
                                                 "|switch|p2a: Foe|Great Tusk, L77|100/100"
                                                 "\n"
                                                 "|turn|1"
                                                 "\n"
                                                 "|move|p2a: Foe|Focus Blast|p1a: Us"
                                                 "\n"
                                                 "|turn|2"
                                                 "\n");
        agent.choose(req, fb);
        const bot::search::SimState zw2 = agent.sampleWorld(agent.buildRootSim(req, fb), fb, 1);
        CHECK(zw2.them.mons[zw2.them.active].c.species.str().rfind("Zoroark", 0) == 0);
        // ...and the phantom bench never adds a second Zoroark.
        for (size_t i = 0; i < zw2.them.mons.size(); ++i) {
            if (i == zw2.them.active) continue;
            CHECK(zw2.them.mons[i].c.species.str().rfind("Zoroark", 0) != 0);
        }
    }

    // --- S15: the server's maybeTrapped hint is not a trap. It must not
    // delete the switch rows or fire "forced: only move" (only a real
    // trapped:true does); and it means nothing for a Ghost-type active,
    // which Shadow Tag / Arena Trap / Magnet Pull cannot hold. ---
    {
        const battle::BattleState state = makeState(
            ">battle-gen9randombattle-s15\n"
            "|player|p1|OurBot|169|\n"
            "|switch|p1a: Us|Garchomp, L80|100/100\n"
            "|switch|p2a: Foe|Dugtrio, L86|100/100\n"
            "|turn|1\n");
        battle::Request req;
        req.moves.push_back({"earthquake", 16, false});
        req.team.push_back(makeSlot(dex, "Garchomp", 80, {"earthquake"}, 100, true));
        req.team.push_back(makeSlot(dex, "Corviknight", 80, {"bravebird"}, 100, false));
        req.maybeTrapped = true;

        bot::SmartAgent agent(dex, 2);
        agent.choose(req, state);
        CHECK(agent.readout().stage != bot::Stage::Forced);     // the hint is not a lock
        CHECK(bot::SmartAgent::maybeTrappedApplies(req, dex));  // Garchomp can be trapped

        battle::Request hard = req;
        hard.maybeTrapped = false;
        hard.trapped = true;
        agent.choose(hard, state);
        CHECK(agent.readout().stage == bot::Stage::Forced);  // a real trap still is

        battle::Request ghost = req;
        ghost.team[0] = makeSlot(dex, "Gengar", 80, {"earthquake"}, 100, true);
        CHECK(!bot::SmartAgent::maybeTrappedApplies(ghost, dex));  // Ghosts are untrappable
        battle::Request teraGhost = req;
        teraGhost.team[0].terastallized = true;
        teraGhost.team[0].teraType = "Ghost";
        CHECK(!bot::SmartAgent::maybeTrappedApplies(teraGhost, dex));
        battle::Request noHint = req;
        noHint.maybeTrapped = false;
        CHECK(!bot::SmartAgent::maybeTrappedApplies(noHint, dex));
    }

    // --- S12: a Choice lock is a field condition. predictSet collapses to
    // lastMove only while the mon is ACTIVE; on the bench its set is the
    // whole pool again. ---
    {
        battle::ObservedPokemon obs;
        obs.species = "Chien-Pao";
        obs.details = "Chien-Pao, L72";
        obs.item = "choiceband";
        obs.lastMove = "iciclecrash";
        obs.active = true;
        auto p = battle::predictSet(obs, dex);
        CHECK(p.possibleMoves.size() == 1 && p.possibleMoves[0] == "iciclecrash");
        obs.active = false;
        p = battle::predictSet(obs, dex);
        CHECK(p.possibleMoves.size() > 1);
        CHECK(contains(p.possibleMoves, "iciclecrash"));
    }

    // --- S12: the turn-order Scarf read fires only when NO other explanation
    // for them outspeeding us is live. Terrain-sourced speed and priority
    // were unguarded: Grassy Glide's +1 under Grassy Terrain (the dex carries
    // priority 0) and Quark Drive / Surge Surfer under Electric Terrain. ---
    {
        const std::string base =
            ">battle-gen9randombattle-s12\n"
            "|player|p1|OurBot|169|\n"
            "|switch|p1a: Us|Garchomp, L80|100/100\n";
        const battle::BattleState grassy = makeState(
            base +
            "|switch|p2a: Foe|Rillaboom, L80|100/100\n"
            "|-fieldstart|move: Grassy Terrain|[from] ability: Grassy Surge|[of] p2a: Foe\n"
            "|turn|1\n");
        const battle::ObservedPokemon& rilla = grassy.opponentTeam()[0];
        CHECK(grassy.terrain() == "grassyterrain");
        CHECK(battle::speedExplainedWithoutScarf(grassy, rilla, "grassyglide", dex));
        CHECK(!battle::speedExplainedWithoutScarf(grassy, rilla, "woodhammer", dex));
        // Without the terrain Grassy Glide is an ordinary priority-0 move.
        const battle::BattleState plain =
            makeState(base + "|switch|p2a: Foe|Rillaboom, L80|100/100\n|turn|1\n");
        CHECK(!battle::speedExplainedWithoutScarf(plain, plain.opponentTeam()[0], "grassyglide",
                                                  dex));

        // Iron Crown: Quark Drive, no Booster Energy in its item pool — only
        // Electric Terrain explains the speed.
        const battle::BattleState electric = makeState(base +
                                                       "|switch|p2a: Foe|Iron Crown, L79|100/100\n"
                                                       "|-fieldstart|move: Electric Terrain\n"
                                                       "|turn|1\n");
        const battle::ObservedPokemon& crown = electric.opponentTeam()[0];
        CHECK(!contains(battle::predictSet(crown, dex).possibleItems, "boosterenergy"));
        CHECK(battle::speedExplainedWithoutScarf(electric, crown, "tachyoncutter", dex));
        const battle::BattleState noTerrain =
            makeState(base + "|switch|p2a: Foe|Iron Crown, L79|100/100\n|turn|1\n");
        CHECK(!battle::speedExplainedWithoutScarf(noTerrain, noTerrain.opponentTeam()[0],
                                                  "tachyoncutter", dex));
        // The pre-existing guards still hold through the shared predicate.
        const battle::BattleState para = makeState(
            base + "|switch|p2a: Foe|Iron Crown, L79|100/100\n|-status|p2a: Foe|par\n|turn|1\n");
        CHECK(
            battle::speedExplainedWithoutScarf(para, para.opponentTeam()[0], "tachyoncutter", dex));
        const battle::BattleState tr = makeState(
            base +
            "|switch|p2a: Foe|Iron Crown, L79|100/100\n|-fieldstart|move: Trick Room\n|turn|1\n");
        CHECK(battle::speedExplainedWithoutScarf(tr, tr.opponentTeam()[0], "tachyoncutter", dex));
    }

    // --- S1: the root's damage-pessimism item is a GUESS, and a guessed
    // Choice Band must not lock the mon into its first click. Chien-Pao has
    // a Choice Band Wallbreaker role and a Boots Setup role; after Icicle
    // Crash the root used to give it choiceband (pessimism) AND choiceLock =
    // iciclecrash, and sampleWorld kept both in every world — one legal move
    // row even in worlds that sampled the Setup role. Now: no root lock
    // without a revealed item, each world draws its own item, and only the
    // worlds that drew the Band are locked. ---
    {
        const battle::BattleState state = makeState(
            ">battle-gen9randombattle-s1\n"
            "|player|p1|OurBot|169|\n"
            "|switch|p1a: Us|Garchomp, L80|100/100\n"
            "|switch|p2a: Foe|Chien-Pao, L72|100/100\n"
            "|turn|1\n"
            "|move|p2a: Foe|Icicle Crash|p1a: Us\n"
            "|-damage|p1a: Us|40/100\n"
            "|turn|2\n");
        battle::Request req;
        req.moves.push_back({"earthquake", 16, false});
        req.team.push_back(makeSlot(dex, "Garchomp", 80, {"earthquake"}, 40, true));
        req.team.push_back(makeSlot(dex, "Corviknight", 80, {"bravebird"}, 100, false));

        bot::SmartAgent agent(dex, 2);
        agent.seed(7);
        agent.choose(req, state);
        const bot::search::SimState root = agent.buildRootSim(req, state);
        const auto& rootFoe = root.them.mons[root.them.active];
        CHECK(rootFoe.c.species == "Chien-Pao");
        CHECK(rootFoe.c.item == "choiceband");  // pessimism still prices the Band...
        CHECK(rootFoe.itemPessimistic);         // ...but flagged as a guess
        CHECK(rootFoe.choiceLock.empty());      // no lock from a guess
        CHECK(rootFoe.lastMove == "iciclecrash");

        int lockedWorlds = 0, freeWorlds = 0;
        for (int w = 2; w < 40; ++w) {
            const bot::search::SimState world = agent.sampleWorld(root, state, w);
            const auto& foe = world.them.mons[world.them.active];
            CHECK(!foe.itemPessimistic);  // every world drew a real item
            const auto rows = bot::search::legalActionsFor(world.them, false, dex);
            size_t moveRows = 0;
            for (const auto& a : rows) {
                if (a.kind == bot::search::Action::Move) ++moveRows;
            }
            if (foe.c.item == "choiceband") {
                CHECK(foe.choiceLock == "iciclecrash");  // world-local lock
                CHECK(moveRows == 1);
                ++lockedWorlds;
            } else {
                CHECK(foe.c.item == "heavydutyboots");
                CHECK(foe.choiceLock.empty());
                CHECK(moveRows > 1);  // Swords Dance and coverage are back
                ++freeWorlds;
            }
        }
        std::printf("S1 worlds: %d locked (Band), %d free (Boots)\n", lockedWorlds, freeWorlds);
        CHECK(lockedWorlds > 0 && freeWorlds > 0);

        // Control: a REVEALED Band locks the root and every world.
        const battle::BattleState revealed = makeState(
            ">battle-gen9randombattle-s1b\n"
            "|player|p1|OurBot|169|\n"
            "|switch|p1a: Us|Garchomp, L80|100/100\n"
            "|switch|p2a: Foe|Chien-Pao, L72|100/100\n"
            "|turn|1\n"
            "|move|p2a: Foe|Icicle Crash|p1a: Us\n"
            "|-damage|p1a: Us|40/100\n"
            "|-item|p2a: Foe|Choice Band|[from] move: Frisk|[of] p1a: Us|[identify]\n"
            "|turn|2\n");
        agent.choose(req, revealed);
        const bot::search::SimState root2 = agent.buildRootSim(req, revealed);
        CHECK(root2.them.mons[root2.them.active].choiceLock == "iciclecrash");
        CHECK(!root2.them.mons[root2.them.active].itemPessimistic);
        for (int w = 2; w < 8; ++w) {
            const bot::search::SimState world = agent.sampleWorld(root2, revealed, w);
            const auto& foe = world.them.mons[world.them.active];
            CHECK(foe.c.item == "choiceband" && foe.choiceLock == "iciclecrash");
        }
    }

    // --- step1/calc: known-itemless sets and our own Protean at the root. ---
    {
        // Jumpluff's roles carry an EMPTY item list: the generator gives it
        // nothing, so predictSet says so and the root Combatant is priced as
        // holding nothing (Acrobatics 110, no Knock Off bonus) — while an
        // ordinary unpinned mon stays "unknown item".
        battle::ObservedPokemon pluff;
        pluff.species = "Jumpluff";
        pluff.details = "Jumpluff, L87";
        CHECK(battle::predictSet(pluff, dex).knownItemless);
        battle::ObservedPokemon chomp;
        chomp.species = "Garchomp";
        chomp.details = "Garchomp, L80";
        CHECK(!battle::predictSet(chomp, dex).knownItemless);
        battle::ObservedPokemon nobody;
        nobody.species = "Missingno";  // not in the data: nothing is known
        CHECK(!battle::predictSet(nobody, dex).knownItemless);

        const auto rootFoe = [&](const std::string& foeLine) {
            const battle::BattleState state = makeState(
                ">battle-gen9randombattle-pl\n"
                "|player|p1|OurBot|169|\n"
                "|switch|p1a: Us|Garchomp, L80|100/100\n" +
                foeLine + "|turn|1\n");
            battle::Request req;
            req.moves.push_back({"earthquake", 16, false});
            req.team.push_back(makeSlot(dex, "Garchomp", 80, {"earthquake"}, 100, true));
            bot::SmartAgent agent(dex, 2);
            agent.choose(req, state);
            return agent.buildRootSim(req, state).them.mons.at(0).c;
        };
        CHECK(rootFoe("|switch|p2a: Foe|Jumpluff, L87|100/100\n").itemGone);
        CHECK(!rootFoe("|switch|p2a: Foe|Garchomp, L80|100/100\n").itemGone);
    }
    {
        // Our active's standing typechange reaches the root: the sim mon
        // carries the live typing, the burned Protean flag (no fresh STAB on
        // the next click) and the base typing to restore on switch-out.
        const battle::BattleState state = makeState(
            ">battle-gen9randombattle-pu\n"
            "|player|p1|OurBot|169|\n"
            "|switch|p1a: Us|Greninja, L80|100/100\n"
            "|switch|p2a: Foe|Garchomp, L80|100/100\n"
            "|turn|1\n"
            "|move|p1a: Us|Ice Beam|p2a: Foe\n"
            "|-start|p1a: Us|typechange|Ice|[from] ability: Protean\n"
            "|-damage|p2a: Foe|40/100\n"
            "|turn|2\n");
        battle::Request req;
        req.moves.push_back({"icebeam", 16, false});
        req.moves.push_back({"darkpulse", 24, false});
        battle::TeamSlot gren = makeSlot(dex, "Greninja", 80, {"icebeam", "darkpulse"}, 100, true);
        gren.ability = "protean";
        req.team.push_back(gren);
        bot::SmartAgent agent(dex, 2);
        agent.choose(req, state);
        const bot::search::SimState root = agent.buildRootSim(req, state);
        const auto& us = root.us.mons.at(0);
        CHECK(us.c.types == data::TypeList{"Ice"});
        CHECK(us.c.proteanUsed);
        CHECK(us.baseTypes == dex.species("Greninja")->types);
    }

    // --- Step 2: DecisionReadout / decision log schema 2 / serial-vs-parallel
    // identity. ---
    {
        const battle::BattleState state = makeState(
            ">battle-gen9randombattle-step2\n"
            "|player|p1|OurBot|169|\n"
            "|switch|p1a: Us|Garchomp, L80|100/100\n"
            "|switch|p2a: Foe|Heatran, L80|100/100\n"
            "|-damage|p2a: Foe|70/100\n"
            "|switch|p2a: Bench|Corviknight, L80|100/100\n"
            "|switch|p2a: Foe|Heatran, L80|70/100\n"
            "|turn|3\n");
        battle::Request req;
        req.moves.push_back({"earthquake", 16, false});
        req.moves.push_back({"dragonclaw", 16, false});
        req.moves.push_back({"swordsdance", 32, false});
        req.team.push_back(
            makeSlot(dex, "Garchomp", 80, {"earthquake", "dragonclaw", "swordsdance"}, 100, true));
        req.team.push_back(makeSlot(dex, "Slowbro", 80, {"scald", "slackoff"}, 100, false));
        req.team.push_back(makeSlot(dex, "Blissey", 80, {"seismictoss"}, 100, false));

        // Same seed, fixed iterations: a 1-thread and a 4-thread agent must
        // produce the identical choice and root table (visits, mixProb,
        // avgScore, every per-world column, the seeds).
        bot::SmartAgentOptions serial;
        serial.useMcts = true;
        serial.sampleWorlds = 4;
        serial.searchIterations = 300;
        serial.seed = 11;
        serial.searchThreads = 1;
        bot::SmartAgentOptions parallel = serial;
        parallel.searchThreads = 4;
        bot::SmartAgent a(dex, serial), b(dex, parallel);
        const std::string ca = a.choose(req, state), cb = b.choose(req, state);
        CHECK(!ca.empty() && ca == cb);
        const bot::DecisionReadout& ra = a.readout();
        const bot::DecisionReadout& rb = b.readout();
        CHECK(ra.stage == bot::Stage::Mcts || ra.stage == bot::Stage::MctsMix);
        CHECK(ra.stage == rb.stage && ra.reason == rb.reason && ra.chosenKey == rb.chosenKey);
        CHECK(ra.v && rb.v && *ra.v == *rb.v);
        CHECK(ra.worldSeeds.size() == 4 && ra.worldSeeds == rb.worldSeeds);
        CHECK(ra.worldIterations == std::vector<int>(4, 300));
        CHECK(!ra.candidates.empty() && ra.candidates.size() == rb.candidates.size());
        bool tablesEqual = ra.candidates.size() == rb.candidates.size();
        for (size_t i = 0; tablesEqual && i < ra.candidates.size(); ++i) {
            const auto& x = ra.candidates[i];
            const auto& y = rb.candidates[i];
            tablesEqual = x.key == y.key && x.visits == y.visits && x.mixProb == y.mixProb &&
                          x.avgScore == y.avgScore && x.worlds.size() == 4 &&
                          x.worlds.size() == y.worlds.size();
            for (size_t w = 0; tablesEqual && w < x.worlds.size(); ++w) {
                tablesEqual = x.worlds[w].visits == y.worlds[w].visits &&
                              x.worlds[w].avgScore == y.worlds[w].avgScore &&
                              x.worlds[w].mixProb == y.worlds[w].mixProb;
            }
        }
        CHECK(tablesEqual);
        // The chosen row is in the table and every row's visits are the sum
        // of its per-world visits.
        bool chosenFound = false;
        for (const auto& c : ra.candidates) {
            double sum = 0;
            for (const auto& w : c.worlds) sum += w.visits;
            CHECK(std::abs(sum - c.visits) < 1e-9);
            if (c.key == ra.chosenKey) chosenFound = true;
        }
        CHECK(chosenFound);

        // Decision log schema 2: a shortcut row logs v/d as null and its
        // stage id; a search row carries the candidate table.
        const std::string path = "agent-test-decisions-" + uniqueSuffix() + ".jsonl";
        std::remove(path.c_str());
        {
            bot::DecisionLog log(path);
            bot::DecisionReadout shortcut;
            shortcut.stage = bot::Stage::GuaranteedKO;
            shortcut.reason = "guaranteed KO";
            shortcut.pwin = 0.6;
            log.logDecision("b1", req, state, "move 1", shortcut);
            log.logDecision("b1", req, state, ca, ra);
        }
        std::ifstream in(path);
        std::string line1, line2;
        CHECK(static_cast<bool>(std::getline(in, line1)));
        CHECK(static_cast<bool>(std::getline(in, line2)));
        in.close();
        std::remove(path.c_str());
        const nlohmann::json j1 = nlohmann::json::parse(line1, nullptr, false);
        const nlohmann::json j2 = nlohmann::json::parse(line2, nullptr, false);
        CHECK(!j1.is_discarded() && !j2.is_discarded());
        CHECK(j1["schema"] == 2 && j1["stage"] == "gko" && j1["v"].is_null() && j1["d"].is_null());
        CHECK(j1["reason"] == "guaranteed KO" && j1["candidates"].empty());
        CHECK(j2["schema"] == 2 && j2["v"].is_number() &&
              j2["candidates"].size() == ra.candidates.size());
        CHECK(j2["worldSeeds"].size() == 4 && j2["chosen"] == ra.chosenKey);
        CHECK(j2["candidates"][0]["worlds"].size() == 4);
    }

    // --- Step 3 / S18: the root import fills the sim's countdowns from the
    // state's counters instead of 0 / a hard-coded 3. ---
    {
        const std::string base =
            ">battle-gen9randombattle-s18\n"
            "|player|p1|OurBot|169|\n"
            "|player|p2|Enemy|170|\n"
            "|switch|p1a: Us|Blissey, L80|100/100\n"
            "|switch|p2a: Foe|Slowking, L82|100/100\n"
            "|turn|1\n";
        battle::Request req;
        req.moves.push_back({"seismictoss", 32, false});
        req.moves.push_back({"softboiled", 16, false});
        req.team.push_back(makeSlot(dex, "Blissey", 80, {"seismictoss", "softboiled"}, 100, true));
        bot::SmartAgent agent(dex, 2);
        // Their Rest: 2 failing turns, one served -> 1; two served -> it wakes
        // and acts on its next click (the counter reads 1, as on the server).
        const std::string rest =
            "|move|p2a: Foe|Rest|p2a: Foe\n|-status|p2a: Foe|slp|[from] move: Rest\n|turn|2\n";
        bot::search::SimState root = agent.buildRootSim(req, makeState(base + rest));
        CHECK(root.them.mons[0].c.status == data::Status::Slp && root.them.mons[0].sleepTurns == 3);
        root = agent.buildRootSim(req, makeState(base + rest + "|cant|p2a: Foe|slp\n|turn|3\n"));
        CHECK(root.them.mons[0].sleepTurns == 2);
        root = agent.buildRootSim(
            req,
            makeState(base + rest + "|cant|p2a: Foe|slp\n|turn|3\n|cant|p2a: Foe|slp\n|turn|4\n"));
        CHECK(root.them.mons[0].c.status == data::Status::Slp &&
              root.them.mons[0].sleepTurns == 1);
        // Their counted volatiles, our Taunt on them included.
        root = agent.buildRootSim(
            req, makeState(base + "|move|p1a: Us|Taunt|p2a: Foe\n|-start|p2a: Foe|move: Taunt\n"
                                  "|-status|p2a: Foe|tox\n|-damage|p2a: Foe|94/100 tox|[from] psn\n"
                                  "|turn|2\n|-damage|p2a: Foe|82/100 tox|[from] psn\n|turn|3\n"
                                  "|-start|p2a: Foe|Salt Cure\n|move|p2a: Foe|Hyper Beam|p1a: Us\n"
                                  "|-mustrecharge|p2a: Foe\n|turn|4\n"));
        CHECK(root.them.mons[0].tauntTurns == 0);  // 3 at turn 1, three |turn|s since
        CHECK(root.them.mons[0].toxCounter == 2 && root.them.mons[0].saltCure);
        CHECK(root.them.mons[0].mustRecharge);
        // A |cant| turn leaves no lastMove for the sim (Protect chain broken)
        // but a revealed Choice lock survives it.
        root = agent.buildRootSim(
            req, makeState(base + "|-item|p2a: Foe|Choice Specs\n|move|p2a: Foe|Scald|p1a: Us\n"
                                  "|turn|2\n|cant|p2a: Foe|par\n|turn|3\n"));
        CHECK(root.them.mons[0].lastMove.empty() && root.them.mons[0].choiceLock == "scald");
        // Field and side durations; ours too (the request reports our sleep).
        battle::Request asleep = req;
        asleep.team[0].condition += " slp";
        root = agent.buildRootSim(
            asleep,
            makeState(base +
                      "|-sidestart|p2: Enemy|Reflect\n|-sidestart|p1: OurBot|move: Tailwind\n"
                      "|-weather|RainDance\n|-fieldstart|move: Trick Room|[of] p2a: Foe\n"
                      "|move|p2a: Foe|Taunt|p1a: Us\n|-start|p1a: Us|move: Taunt\n"
                      "|move|p1a: Us|Rest|p1a: Us\n|-status|p1a: Us|slp|[from] move: Rest\n"
                      "|turn|2\n"));
        CHECK(root.them.reflectTurns == 4 && root.us.tailwindTurns == 3);
        CHECK(root.weatherTurns == 4 && root.trickRoomTurns == 4);
        CHECK(root.us.mons[0].tauntTurns == 2);  // 3 (we had not moved yet) - 1 |turn|
        CHECK(root.us.mons[0].c.status == data::Status::Slp && root.us.mons[0].sleepTurns == 3);
        // Unknown durations stay 0 (never expire): a reflect the state never
        // saw start keeps the sim's legacy semantics via the flag alone.
        CHECK(agent.buildRootSim(req, makeState(base)).trickRoomTurns == 0);
    }

    // --- S17: the bench copy of our active keeps the FULL move list. A
    // disabled Fake Out is absent from the root's candidate list, but a
    // switch-out-and-back-in restores it; a PP-less move never returns. ---
    {
        const battle::BattleState state = makeState(
            ">battle-gen9randombattle-s17\n"
            "|player|p1|OurBot|169|\n"
            "|switch|p1a: Us|Lopunny, L82|100/100\n"
            "|switch|p2a: Foe|Slowking, L82|100/100\n"
            "|turn|1\n|turn|2\n");
        battle::Request req;
        req.moves.push_back({"fakeout", 16, true});
        req.moves.push_back({"closecombat", 8, false});
        req.moves.push_back({"uturn", 0, false});
        req.moves.push_back({"return", 32, false});
        req.team.push_back(
            makeSlot(dex, "Lopunny", 82, {"fakeout", "closecombat", "uturn", "return"}, 100, true));
        req.team.push_back(makeSlot(dex, "Garchomp", 80, {"earthquake"}, 100, false));
        bot::SmartAgent agent(dex, 2);
        const bot::search::SimState root = agent.buildRootSim(req, state);
        const auto& active = root.us.mons[0];
        CHECK(!active.moves.contains("fakeout") && !active.moves.contains("uturn"));
        CHECK(active.fullMoves == (std::vector<std::string>{"fakeout", "closecombat", "return"}));
        bot::search::Action out;
        out.kind = bot::search::Action::Switch;
        out.switchTo = 1;
        bot::search::Action back;
        back.kind = bot::search::Action::Switch;
        back.switchTo = 0;
        bot::search::Action theirs;
        theirs.moveId = "splash";
        const bot::search::SimState benched = bot::search::simulateTurn(root, out, theirs, dex);
        CHECK(benched.us.active == 1);
        CHECK(benched.us.mons[0].moves == data::MoveList(active.fullMoves));  // restored on leaving
        const bot::search::SimState returned =
            bot::search::simulateTurn(benched, back, theirs, dex);
        CHECK(returned.us.active == 0 && returned.us.mons[0].moves.contains("fakeout"));
        CHECK(!returned.us.mons[0].moves.contains("uturn"));
        // A benched mon's PP is remembered from the request that last had it
        // active: its 0-PP move stays out of its bench list.
        battle::BattleState remembered = state;
        battle::Request earlier;
        earlier.moves.push_back({"earthquake", 0, false});
        earlier.moves.push_back({"dragonclaw", 10, false});
        earlier.team.push_back(
            makeSlot(dex, "Garchomp", 80, {"earthquake", "dragonclaw"}, 100, true));
        remembered.setRequest(earlier);
        req.team[1] = makeSlot(dex, "Garchomp", 80, {"earthquake", "dragonclaw"}, 100, false);
        const bot::search::SimState root2 = agent.buildRootSim(req, remembered);
        CHECK(root2.us.mons[1].moves == std::vector<std::string>{"dragonclaw"});
    }

    // --- S7: our transformed Ditto is priced with the copied species' stats
    // (at the target's level), types and weight; HP stays Ditto's. ---
    {
        const battle::BattleState state = makeState(
            ">battle-gen9randombattle-s7\n"
            "|player|p1|OurBot|169|\n"
            "|switch|p1a: Blob|Ditto, L86|100/100\n"
            "|switch|p2a: Foe|Slowking, L82|100/100\n"
            "|-transform|p1a: Blob|p2a: Foe|[from] ability: Imposter\n"
            "|turn|1\n");
        battle::Request req;
        req.moves.push_back({"scald", 5, false});
        battle::TeamSlot slot = makeSlot(dex, "Ditto", 86, {"scald"}, 100, true);
        slot.ident = "p1: Blob";
        req.team.push_back(slot);
        bot::SmartAgent agent(dex, 2);
        // (A reference into the temporary SimState dangled here before the
        // state became plain data — freed heap memory happened to survive.)
        const bot::search::SimState root = agent.buildRootSim(req, state);
        const auto& us = root.us.mons[0].c;
        const battle::calc::Stats copied =
            battle::calc::estimateRandbatsStats(dex.species("Slowking")->baseStats, 82);
        CHECK(us.stats.spa == copied.spa && us.stats.def == copied.def);
        CHECK(us.stats.hp == slot.maxHp());
        CHECK(us.types == dex.species("Slowking")->types);
        // Untransformed: Ditto's own numbers.
        const battle::BattleState plain = makeState(
            ">battle-gen9randombattle-s7b\n|player|p1|OurBot|169|\n"
            "|switch|p1a: Blob|Ditto, L86|100/100\n|switch|p2a: Foe|Slowking, "
            "L82|100/100\n|turn|1\n");
        CHECK(agent.buildRootSim(req, plain).us.mons[0].c.stats.spa == slot.stats.spa);
    }

    // --- Regenerator / Natural Cure on the way out are silent in the log: a
    // benched foe has more HP, or no status, than it was last seen with. ---
    {
        const std::string log =
            ">battle-gen9randombattle-regen\n"
            "|player|p1|OurBot|169|\n"
            "|switch|p1a: Us|Blissey, L80|100/100\n"
            "|switch|p2a: Pex|Toxapex, L82|100/100\n"
            "|turn|1\n|-damage|p2a: Pex|40/100\n|turn|2\n"
            "|switch|p2a: Al|Altaria, L89|100/100\n|-status|p2a: Al|par\n|turn|3\n"
            "|switch|p2a: Foe|Garchomp, L80|100/100\n|turn|4\n";
        battle::Request req;
        req.moves.push_back({"seismictoss", 32, false});
        req.team.push_back(makeSlot(dex, "Blissey", 80, {"seismictoss"}, 100, true));
        bot::SmartAgent agent(dex, 2);
        const battle::BattleState state = makeState(log);
        const bot::search::SimState world =
            agent.sampleWorld(agent.buildRootSim(req, state), state, 0);
        CHECK(world.them.mons[0].c.ability == "regenerator");
        CHECK(world.them.mons[0].c.hpPercent == 73);
        CHECK(world.them.mons[1].c.ability != "naturalcure" ||
              world.them.mons[1].c.status == data::Status::None);
    }

    // --- S10: a |drag| restarts the stay streak (and the arrival's
    // turnsOnField); a |cant| turn advances it. ---
    {
        const std::string base =
            ">battle-gen9randombattle-s10\n"
            "|player|p1|OurBot|169|\n"
            "|switch|p1a: Us|Blissey, L80|100/100\n"
            "|switch|p2a: Foe|Slowking, L82|100/100\n"
            "|turn|1\n|move|p2a: Foe|Scald|p1a: Us\n|turn|2\n|move|p2a: Foe|Scald|p1a: Us\n"
            "|turn|3\n|move|p2a: Foe|Scald|p1a: Us\n";
        battle::Request req;
        req.moves.push_back({"seismictoss", 32, false});
        req.team.push_back(makeSlot(dex, "Blissey", 80, {"seismictoss"}, 100, true));
        bot::SmartAgent agent(dex, 2);
        CHECK(agent.buildRootSim(req, makeState(base + "|turn|4\n")).themStayStreak == 3);
        const std::string dragged = base + "|drag|p2a: Other|Garchomp, L80|100/100\n|turn|4\n";
        bot::search::SimState root = agent.buildRootSim(req, makeState(dragged));
        CHECK(root.themStayStreak == 0);
        CHECK(root.them.mons[root.them.active].c.species == "Garchomp");
        CHECK(root.them.mons[root.them.active].turnsOnField == 1);
        root = agent.buildRootSim(req, makeState(dragged + "|cant|p2a: Other|par\n|turn|5\n"));
        CHECK(root.themStayStreak == 1);
        CHECK(root.them.mons[root.them.active].turnsOnField == 2);
    }

    // --- Step 3 / S5: contradictory evidence relaxes item -> ability -> tera
    // instead of collapsing the mon to its revealed moves with no ability and
    // no item. ---
    {
        // Garchomp with a Frisked Air Balloon: no role carries it. The item is
        // dropped, the moves-compatible roles stand.
        battle::ObservedPokemon chomp;
        chomp.species = "Garchomp";
        chomp.details = "Garchomp, L74";
        chomp.moves = {"swordsdance"};  // Setup Sweeper only
        chomp.originalItem = "airballoon";
        const battle::PredictedSet p = battle::predictSet(chomp, dex);
        CHECK(contains(p.possibleMoves, "swordsdance"));
        CHECK(p.possibleMoves.size() > 1);  // the role's whole pool, not one move
        CHECK(contains(p.possibleAbilities, "roughskin"));
        CHECK(!contains(p.possibleMoves, "stealthrock"));  // Fast Support still excluded
        std::mt19937 rng(5);
        const battle::SampledRevealed r = battle::sampleRevealedSet(chomp, dex, rng);
        CHECK(r.moves.size() == 4 && r.ability == "roughskin");
        // Ability contradicted too (a wrong read): the ability falls next, the
        // revealed move still narrows the roles.
        chomp.ability = "levitate";
        const battle::PredictedSet q = battle::predictSet(chomp, dex);
        CHECK(contains(q.possibleMoves, "swordsdance") && q.possibleMoves.size() > 1);
        CHECK(!contains(q.possibleMoves, "stealthrock"));
        // Everything contradicted, even the tera: the role union is the floor
        // and the revealed move is always in it.
        chomp.moves = {"tackle"};  // in no Garchomp role
        chomp.teraType = "Bug";
        const battle::PredictedSet u = battle::predictSet(chomp, dex);
        CHECK(contains(u.possibleMoves, "tackle"));
        CHECK(contains(u.possibleMoves, "stealthrock") && contains(u.possibleMoves, "swordsdance"));
        // Species missing from the data: the revealed moves alone.
        battle::ObservedPokemon unknown;
        unknown.species = "Missingno";
        unknown.details = "Missingno, L80";
        unknown.moves = {"tackle"};
        CHECK(battle::predictSet(unknown, dex).possibleMoves == std::vector<std::string>{"tackle"});
        // Strict fit (the Zoroark disproof test) is NOT relaxed.
        CHECK(!battle::anyRoleCompatible(chomp, dex));
        battle::ObservedPokemon clean;
        clean.species = "Garchomp";
        clean.details = "Garchomp, L74";
        clean.moves = {"swordsdance"};
        CHECK(battle::anyRoleCompatible(clean, dex));
    }

    // --- Step 3 / S6: a knocked-off item is never re-pinned as held, and a
    // Booster Energy popped on an EARLIER stay does not re-arm on re-entry. ---
    {
        const std::string base =
            ">battle-gen9randombattle-s6\n"
            "|player|p1|OurBot|169|\n"
            "|switch|p1a: Us|Blissey, L80|100/100\n";
        battle::Request req;
        req.moves.push_back({"seismictoss", 32, false});
        req.team.push_back(makeSlot(dex, "Blissey", 80, {"seismictoss"}, 100, true));
        bot::SmartAgent agent(dex, 2, true, 200, 2);
        // Ditto's only item is a Choice Scarf: knocked off, the root must not
        // hand it back (1.5x Speed + a lock on an itemless mon).
        const battle::BattleState knocked =
            makeState(base +
                      "|switch|p2a: Foe|Ditto, L87|100/100\n"
                      "|turn|1\n"
                      "|move|p1a: Us|Knock Off|p2a: Foe\n"
                      "|-damage|p2a: Foe|80/100\n"
                      "|-enditem|p2a: Foe|Choice Scarf|[from] move: Knock Off|[of] p1a: Us\n"
                      "|turn|2\n");
        const bot::search::SimState sim = agent.buildRootSim(req, knocked);
        CHECK(sim.them.mons[sim.them.active].c.itemGone);
        CHECK(sim.them.mons[sim.them.active].c.item.empty());
        // Booster Energy: active during the stay it popped ...
        const std::string tusk = base +
                                 "|switch|p2a: Foe|Great Tusk, L77|100/100\n"
                                 "|-enditem|p2a: Foe|Booster Energy\n"
                                 "|-activate|p2a: Foe|ability: Protosynthesis|[fromitem]\n"
                                 "|-start|p2a: Foe|protosynthesisatk\n"
                                 "|turn|1\n";
        const battle::BattleState popped = makeState(tusk);
        const bot::search::SimState s1 = agent.buildRootSim(req, popped);
        CHECK(s1.them.mons[s1.them.active].c.boosterActivated);
        // ... but not on a later re-entry.
        const battle::BattleState reentered = makeState(tusk +
                                                        "|switch|p2a: Other|Blissey, L85|100/100\n"
                                                        "|turn|2\n"
                                                        "|switch|p2a: Foe|Great Tusk, L77|100/100\n"
                                                        "|turn|3\n");
        const bot::search::SimState s2 = agent.buildRootSim(req, reentered);
        CHECK(!s2.them.mons[s2.them.active].c.boosterActivated);
        CHECK(s2.them.mons[s2.them.active].c.itemGone);
    }

    // --- Step 3 / S13: the Boots read needs hazards that could have chipped
    // the arrival. Spikes alone say nothing about a Flying-type; Stealth
    // Rock does. ---
    {
        const std::string base =
            ">battle-gen9randombattle-s13\n"
            "|player|p1|OurBot|169|\n"
            "|player|p2|Enemy|170|1200\n"
            "|switch|p1a: Us|Blissey, L80|100/100\n"
            "|switch|p2a: Lead|Blissey, L85|100/100\n";
        const battle::BattleState spikes =
            makeState(base +
                      "|-sidestart|p2: Enemy|Spikes\n"
                      "|switch|p2a: Foe|Tornadus-Therian, L79|100/100\n"
                      "|turn|2\n");
        const battle::PredictedSet ps = battle::predictSet(spikes.opponentTeam()[1], dex);
        CHECK(ps.possibleItems.size() > 1);  // Specs / AV still on the table
        const battle::BattleState rocks =
            makeState(base +
                      "|-sidestart|p2: Enemy|move: Stealth Rock\n"
                      "|switch|p2a: Foe|Tornadus-Therian, L79|100/100\n"
                      "|turn|2\n");
        const battle::PredictedSet pr = battle::predictSet(rocks.opponentTeam()[1], dex);
        CHECK(pr.possibleItems == std::vector<std::string>{"heavydutyboots"});
        // A grounded arrival over Spikes still reads Boots.
        const battle::BattleState grounded = makeState(base +
                                                       "|-sidestart|p2: Enemy|Spikes\n"
                                                       "|switch|p2a: Foe|Chien-Pao, L72|100/100\n"
                                                       "|turn|2\n");
        const battle::PredictedSet pg = battle::predictSet(grounded.opponentTeam()[1], dex);
        CHECK(pg.possibleItems == std::vector<std::string>{"heavydutyboots"});
    }

    // --- Step 7 / gate_belief: the live belief drives the sampled worlds
    // and the root pins ONLY behind the flag. (a) flag off: a state carrying
    // beliefs samples the same worlds as one without; (b) flag on: a Frisked
    // item pins every world, a damage observation that excludes the Band
    // shifts the item marginal (and the worlds), (c) a benched mon's belief
    // survives switches and the manager's snapshot copy. ---
    {
        const std::string base =
            ">battle-gen9randombattle-belief\n"
            "|player|p1|OurBot|169|\n"
            "|switch|p1a: Garchomp|Garchomp, L80|100/100\n"
            "|switch|p2a: Foe|Chien-Pao, L72|100/100\n"
            "|turn|1\n";
        battle::Request req;
        req.moves.push_back({"earthquake", 16, false});
        req.team.push_back(makeSlot(dex, "Garchomp", 80, {"earthquake"}, 100, true));
        req.team.push_back(makeSlot(dex, "Corviknight", 80, {"bravebird"}, 100, false));
        const int ourMaxHp = req.team[0].maxHp();
        // A state with the dex attached (the live path) and the request set
        // BEFORE the frame, like the manager (the defender must be known when
        // their move lands).
        const auto beliefState = [&](const std::string& frame) {
            battle::BattleState s;
            s.setDex(&dex);
            s.setRequest(req);
            for (const auto& msg : protocol::parseFrame(frame)) s.observe(msg, "ourbot");
            return s;
        };
        const auto describe = [](const bot::search::SimState& w) {
            std::string out;
            for (const auto& m : w.them.mons) {
                out += m.c.species.str() + "/" + m.c.item.str() + "/" + m.c.ability.str() + "/";
                for (const auto& mv : m.moves) out += mv.str() + ",";
                out += m.itemPessimistic ? "P;" : ";";
            }
            return out;
        };
        const std::string frame =
            base + "|move|p2a: Foe|Sacred Sword|p1a: Garchomp\n|-damage|p1a: Garchomp|" +
            std::to_string(ourMaxHp * 60 / 100) + "/" + std::to_string(ourMaxHp) + "\n|turn|2\n";

        // (a) flag off: byte-identical worlds and root with or without beliefs.
        {
            const battle::BattleState plain = makeState(frame);
            const battle::BattleState withBeliefs = beliefState(frame);
            CHECK(withBeliefs.beliefs().beliefAt(0) != nullptr);
            CHECK(withBeliefs.beliefs().damageEvents() == 1);  // the tracker saw the hit...
            bot::SmartAgent a(dex, 2), b(dex, 2);
            a.seed(11);
            b.seed(11);
            a.choose(req, plain);
            b.choose(req, withBeliefs);
            const bot::search::SimState rootA = a.buildRootSim(req, plain);
            const bot::search::SimState rootB = b.buildRootSim(req, withBeliefs);
            CHECK(describe(rootA) == describe(rootB));
            int same = 0;
            for (int w = 0; w < 12; ++w) {
                if (describe(a.sampleWorld(rootA, plain, w)) ==
                    describe(b.sampleWorld(rootB, withBeliefs, w))) {
                    ++same;
                }
            }
            CHECK(same == 12);  // ...and the flag-off sampler never reads it
        }

        bot::SmartAgentOptions on;
        on.searchDepth = 2;
        on.gates.belief = true;

        // (b1) a Frisk-revealed Band pins every world (hard reveal).
        {
            const battle::BattleState revealed =
                beliefState(base +
                            "|-item|p2a: Foe|Choice Band|[from] ability: Frisk|[of] p1a: Garchomp\n"
                            "|move|p2a: Foe|Sacred Sword|p1a: Garchomp\n|-damage|p1a: Garchomp|" +
                            std::to_string(ourMaxHp * 60 / 100) + "/" + std::to_string(ourMaxHp) +
                            "\n|turn|2\n");
            const auto marg = revealed.beliefs().beliefAt(0)->marginals();
            CHECK(std::fabs(marg.item.at("choiceband") - 1.0) < 1e-9);
            bot::SmartAgent agent(dex, on);
            agent.seed(5);
            agent.choose(req, revealed);
            const bot::search::SimState root = agent.buildRootSim(req, revealed);
            CHECK(root.them.mons[root.them.active].c.item == "choiceband");
            CHECK(!root.them.mons[root.them.active].itemPessimistic);
            for (int w = 2; w < 20; ++w) {
                const bot::search::SimState world = agent.sampleWorld(root, revealed, w);
                CHECK(world.them.mons[world.them.active].c.item == "choiceband");
                CHECK(world.them.mons[world.them.active].choiceLock == "sacredsword");
            }
            // worldSets is logged on every MCTS decision, flag-independently:
            // species / role / item / ability per revealed mon per world.
            for (const bool flag : {false, true}) {
                bot::SmartAgentOptions mctsOpts;
                mctsOpts.useMcts = true;
                mctsOpts.sampleWorlds = 3;
                mctsOpts.searchIterations = 60;
                mctsOpts.searchThreads = 1;
                mctsOpts.gates.belief = flag;
                bot::SmartAgent mctsAgent(dex, mctsOpts);
                mctsAgent.choose(req, revealed);
                const auto& ws = mctsAgent.readout().worldSets;
                CHECK(ws.size() == 3);
                for (const auto& world : ws) {
                    CHECK(world.size() == 1);
                    if (world.empty()) continue;
                    CHECK(world[0].species == "Chien-Pao");
                    CHECK(world[0].item == "choiceband");
                    CHECK(!world[0].role.empty());
                }
            }
        }

        // (b2) a damage observation that excludes the Band. Chien-Pao's
        // Wallbreaker role holds the Band, its Setup role Boots, both carry
        // Sacred Sword (neutral into Garchomp, so no hit is a KO clip): a hit
        // in the Boots band (1x) and outside the Band band (1.5x) moves the item
        // marginal to Boots, and the flag-on worlds follow. Mutation guard:
        // a hit in the Band band moves it the other way.
        {
            const battle::BattleState fresh = makeState(base);
            const battle::ObservedPokemon& foe0 = fresh.opponentTeam()[0];
            battle::calc::Combatant atk = battle::observedCombatant(foe0, battle::Boosts{}, dex);
            atk.ability = "swordofruin";  // both roles' only ability (the belief prices it)
            battle::calc::Combatant def;
            def.level = 80;
            def.species = "Garchomp";
            def.stats = {ourMaxHp,
                         req.team[0].stats.atk,
                         req.team[0].stats.def,
                         req.team[0].stats.spa,
                         req.team[0].stats.spd,
                         req.team[0].stats.spe};
            def.types = dex.species("Garchomp")->types;
            def.itemGone = true;
            const data::MoveData& crash = *dex.move("sacredsword");
            const auto bandOf = [&](const char* item) {
                atk.item = item;
                // Both roles' EV spreads price the same for a physical hit
                // (the belief unions them per hypothesis anyway).
                return battle::calc::estimateDamage(atk, def, crash, dex);
            };
            const battle::calc::DamageEstimate boots = bandOf("heavydutyboots");
            const battle::calc::DamageEstimate band = bandOf("choiceband");
            CHECK(band.minPercent > boots.maxPercent + 2);  // the bands are disjoint
            const auto withHit = [&](double pct) {
                const int hpAfter = static_cast<int>(std::lround(ourMaxHp * (100.0 - pct) / 100));
                return beliefState(base + "|move|p2a: Foe|Sacred Sword|p1a: Garchomp\n" +
                                   "|-damage|p1a: Garchomp|" + std::to_string(hpAfter) + "/" +
                                   std::to_string(ourMaxHp) + "\n|turn|2\n");
            };
            const battle::BattleState bootsHit = withHit((boots.minPercent + boots.maxPercent) / 2);
            const battle::BattleState bandHit = withHit((band.minPercent + band.maxPercent) / 2);
            const auto pBand = [](const battle::BattleState& s) {
                const auto m = s.beliefs().beliefAt(0)->marginals();
                const auto it = m.item.find("choiceband");
                return it == m.item.end() ? 0.0 : it->second;
            };
            std::printf("belief: P(Band) after a Boots-band hit %.3f, after a Band-band hit %.3f\n",
                        pBand(bootsHit), pBand(bandHit));
            CHECK(pBand(bootsHit) < 0.25);
            CHECK(pBand(bandHit) > 0.75);

            const auto countBand = [&](const battle::BattleState& s) {
                bot::SmartAgent agent(dex, on);
                agent.seed(3);
                agent.choose(req, s);
                const bot::search::SimState root = agent.buildRootSim(req, s);
                int locked = 0;
                for (int w = 2; w < 62; ++w) {
                    const bot::search::SimState world = agent.sampleWorld(root, s, w);
                    const auto& foe = world.them.mons[world.them.active];
                    CHECK(!foe.itemPessimistic);
                    if (foe.c.item == "choiceband") {
                        CHECK(foe.choiceLock == "sacredsword");
                        ++locked;
                    } else {
                        CHECK(foe.c.item == "heavydutyboots");
                    }
                }
                return locked;
            };
            const int lockedBoots = countBand(bootsHit);
            const int lockedBand = countBand(bandHit);
            std::printf(
                "belief worlds: Band drawn in %d/60 (Boots-band hit) vs %d/60 (Band-band hit)\n",
                lockedBoots, lockedBand);
            CHECK(lockedBoots < 18);
            CHECK(lockedBand > 42);
            // The root still prices the Band pessimistically while it is
            // possible (S1): the pin is the worlds' job, not the root's.
            bot::SmartAgent agent(dex, on);
            agent.choose(req, bootsHit);
            const bot::search::SimState root = agent.buildRootSim(req, bootsHit);
            CHECK(root.them.mons[root.them.active].c.item == "choiceband");
            CHECK(root.them.mons[root.them.active].itemPessimistic);

            // (c) the benched mon's belief survives their switches and the
            // per-decision snapshot copy.
            battle::BattleState later = bootsHit;
            for (const auto& msg : protocol::parseFrame(
                     "|switch|p2a: Foe2|Kingambit, L78|100/100\n|turn|3\n"
                     "|move|p1a: Garchomp|Earthquake|p2a: Foe2\n|-damage|p2a: Foe2|60/100\n"
                     "|switch|p2a: Foe|Chien-Pao, L72|100/100\n|turn|4\n")) {
                later.observe(msg, "ourbot");
            }
            CHECK(later.opponentTeam().size() == 2);
            CHECK(later.opponentActive()->species == "Chien-Pao");
            CHECK(pBand(later) < 0.25);
            CHECK(later.beliefs().beliefAt(1) != nullptr);  // Kingambit has one too
            const battle::BattleState snapshot = later;     // the manager's copy
            CHECK(pBand(snapshot) < 0.25);
            CHECK(snapshot.beliefs().damageEvents() == 1);
        }

        // The per-message cost of the tracker and its copy (the manager
        // snapshots the state once per decision).
        {
            const std::vector<protocol::Message> msgs = protocol::parseFrame(frame);
            const auto time = [&](bool withDex) {
                const auto t0 = std::chrono::steady_clock::now();
                for (int i = 0; i < 200; ++i) {
                    battle::BattleState s;
                    if (withDex) s.setDex(&dex);
                    s.setRequest(req);
                    for (const auto& msg : msgs) s.observe(msg, "ourbot");
                }
                return std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() -
                                                                 t0)
                           .count() /
                       (200.0 * msgs.size());
            };
            const double plainUs = time(false), beliefUs = time(true);
            battle::BattleState s = beliefState(frame);
            const auto t0 = std::chrono::steady_clock::now();
            for (int i = 0; i < 1000; ++i) {
                battle::BattleState copy = s;
                (void)copy;
            }
            const double copyUs =
                std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - t0)
                    .count() /
                1000.0;
            std::printf(
                "belief tracker: %.1f us/line without dex, %.1f us/line with (%zu lines, "
                "1 damage band); snapshot copy %.1f us; sizeof(OpponentBelief)=%zu\n",
                plainUs, beliefUs, msgs.size(), copyUs, sizeof(battle::OpponentBelief));
        }
    }

    // --- Step 3 / S9: the Zoroark world respects the family clause, is
    // disproved by a revealed item that fits no Zoroark role, and keeps the
    // disguise species on the bench. ---
    {
        const std::string base =
            ">battle-gen9randombattle-zoro2\n"
            "|player|p1|OurBot|169|\n"
            "|switch|p1a: Us|Blissey, L80|100/100\n";
        battle::Request req;
        req.moves.push_back({"seismictoss", 32, false});
        req.team.push_back(makeSlot(dex, "Blissey", 80, {"seismictoss"}, 100, true));
        bot::SmartAgent agent(dex, 2, true, 200, 2);
        // Baseline: Great Tusk with nothing revealed -> the world IS Zoroark
        // and Great Tusk sits on the bench, one hidden slot consumed.
        const battle::BattleState fresh =
            makeState(base + "|switch|p2a: Foe|Great Tusk, L77|100/100\n|turn|1\n");
        agent.choose(req, fresh);
        const bot::search::SimState zw =
            agent.sampleWorld(agent.buildRootSim(req, fresh), fresh, 1);
        CHECK(zw.them.mons[zw.them.active].c.species.str().rfind("Zoroark", 0) == 0);
        bool tuskOnBench = false;
        for (size_t i = 0; i < zw.them.mons.size(); ++i) {
            if (i != zw.them.active && zw.them.mons[i].c.species == "Great Tusk")
                tuskOnBench = true;
        }
        CHECK(tuskOnBench);
        CHECK(zw.them.mons.size() == 6 && zw.them.hiddenCount == 0);
        // Family clause: a revealed Zoroark-Hisui rules the Unova one out too.
        const battle::BattleState hisui = makeState(base +
                                                    "|switch|p2a: Zo|Zoroark-Hisui, L80|100/100\n"
                                                    "|switch|p2a: Foe|Great Tusk, L77|100/100\n"
                                                    "|turn|2\n");
        agent.choose(req, hisui);
        const bot::search::SimState hw =
            agent.sampleWorld(agent.buildRootSim(req, hisui), hisui, 1);
        CHECK(hw.them.mons[hw.them.active].c.species == "Great Tusk");
        // Disproof by item: a Frisked Leftovers fits no Zoroark role.
        const battle::BattleState frisked =
            makeState(base +
                      "|switch|p2a: Foe|Great Tusk, L77|100/100\n"
                      "|-item|p2a: Foe|Leftovers|[from] ability: Frisk|[of] p1a: Us\n"
                      "|turn|1\n");
        agent.choose(req, frisked);
        const bot::search::SimState fw =
            agent.sampleWorld(agent.buildRootSim(req, frisked), frisked, 1);
        CHECK(fw.them.mons[fw.them.active].c.species == "Great Tusk");
    }

    // --- Step 3 / M9: drawRoleMoves is the generator's own moveset builder
    // (teams.ts randomMoveset / cullMovePool port). ---
    {
        std::mt19937 rng(3);
        const battle::TeamDetails none;
        const auto roleOf = [&](const char* species, const char* role) {
            const data::RandbatsSet* set = dex.randbats(species);
            for (const auto& r : set->roles) {
                if (r.name == role) return &r;
            }
            return static_cast<const data::RandbatsRole*>(nullptr);
        };
        // Charizard Setup Sweeper {DD, EQ, Flare Blitz, Outrage, SD}: the
        // PHYSICAL_SETUP x PHYSICAL_SETUP cull means never DD + SD (the old
        // sampler drew both in 64% of worlds), so it is always EQ + FB + Outrage.
        const data::RandbatsRole* zard = roleOf("Charizard", "Setup Sweeper");
        CHECK(zard != nullptr);
        int ddAndSd = 0, both = 0, full = 0;
        for (int i = 0; i < 60 && zard; ++i) {
            const auto m = battle::sampleRoleSet("Charizard", *zard, "Dragon", {}, none, dex, rng);
            CHECK(m.moves.size() == 4);
            if (contains(m.moves, "dragondance") && contains(m.moves, "swordsdance")) ++ddAndSd;
            if (contains(m.moves, "dragondance") || contains(m.moves, "swordsdance")) ++both;
            if (contains(m.moves, "earthquake") && contains(m.moves, "flareblitz") &&
                contains(m.moves, "outrage")) {
                ++full;
            }
        }
        CHECK(ddAndSd == 0 && both == 60 && full == 60);
        // Volcarona Tera Blast user (pool 6 incl. Quiver Dance): the role
        // always carries Tera Blast AND a setup move (22% of the old worlds
        // lacked the setup move).
        const data::RandbatsRole* volc = roleOf("Volcarona", "Tera Blast user");
        CHECK(volc != nullptr);
        int tbSetup = 0;
        for (int i = 0; i < 40 && volc; ++i) {
            const auto m = battle::sampleRoleSet("Volcarona", *volc, "Ground", {}, none, dex, rng);
            if (contains(m.moves, "terablast") && contains(m.moves, "quiverdance")) ++tbSetup;
        }
        CHECK(tbSetup == 40);
        // Seeded reveals survive and are culled around: a revealed Swords
        // Dance keeps DD out of every draw.
        int withDd = 0;
        for (int i = 0; i < 30 && zard; ++i) {
            const auto m = battle::sampleRoleSet("Charizard", *zard, "Dragon", {"swordsdance"},
                                                 none, dex, rng);
            CHECK(contains(m.moves, "swordsdance"));
            if (contains(m.moves, "dragondance")) ++withDd;
        }
        CHECK(withDd == 0);
        // Team details cull: a Bulky Support whose team already has removal
        // is not forced onto Defog (Mandibuzz: Defog enforced only when the
        // team lacks a remover).
        const data::RandbatsRole* mandi = roleOf("Mandibuzz", "Bulky Support");
        CHECK(mandi != nullptr);
        int defogFresh = 0, defogCovered = 0;
        battle::TeamDetails covered;
        covered.rapidSpin = true;
        for (int i = 0; i < 40 && mandi; ++i) {
            if (contains(
                    battle::sampleRoleSet("Mandibuzz", *mandi, "Steel", {}, none, dex, rng).moves,
                    "defog")) {
                ++defogFresh;
            }
            if (contains(battle::sampleRoleSet("Mandibuzz", *mandi, "Steel", {}, covered, dex, rng)
                             .moves,
                         "defog")) {
                ++defogCovered;
            }
        }
        CHECK(defogFresh == 40 && defogCovered < 40);
        // Ability weights from data/gen9_role_abilities.json: Kingdra's Fast
        // Bulky Setup lists Sniper / Swift Swim, the generator gives Sniper
        // (Swift Swim only with a rain setter on the team: 0 of 137 samples).
        const data::RandbatsRole* king = roleOf("Kingdra", "Fast Bulky Setup");
        CHECK(king != nullptr && king->abilityWeights.size() == 2);
        int sniper = 0;
        for (int i = 0; i < 40 && king; ++i) {
            if (battle::sampleRoleSet("Kingdra", *king, "Water", {}, none, dex, rng).ability ==
                "sniper") {
                ++sniper;
            }
        }
        CHECK(sniper == 40);
    }

    // --- Step 3: the generator's team constraints in sampleHiddenTeam. ---
    {
        std::mt19937 rng(9);
        const auto revealedOf = [&](const char* species) {
            battle::ObservedPokemon o;
            o.species = species;
            o.details = std::string(species) + ", L80";
            std::vector<battle::ObservedPokemon> v{o};
            return v;
        };
        // One level-100 mon per team: Luvdisc revealed -> no hidden L100.
        int l100 = 0, draws = 0;
        for (int i = 0; i < 200; ++i) {
            for (const auto& hm : battle::sampleHiddenTeam(revealedOf("Luvdisc"), 5, dex, rng)) {
                ++draws;
                if (hm.level == 100) ++l100;
            }
        }
        CHECK(draws == 1000 && l100 == 0);
        // <= 1 double-weak per attacking type: Scizor (4x Fire) revealed ->
        // no hidden 4x Fire-weak teammate.
        int fire4 = 0;
        for (int i = 0; i < 200; ++i) {
            for (const auto& hm : battle::sampleHiddenTeam(revealedOf("Scizor"), 5, dex, rng)) {
                if (dex.effectiveness(data::Type::Fire, dex.species(hm.species)->types) > 2.0)
                    ++fire4;
            }
        }
        CHECK(fire4 == 0);
        // Species pairs: Volbeat rules Illumise out; Ribombee rules every
        // other web setter out; Ogerpon counts as the team's Tera Blast user.
        int illumise = 0, webs = 0, teraBlast = 0;
        for (int i = 0; i < 200; ++i) {
            for (const auto& hm : battle::sampleHiddenTeam(revealedOf("Volbeat"), 5, dex, rng)) {
                if (hm.species == "Illumise") ++illumise;
            }
            for (const auto& hm : battle::sampleHiddenTeam(revealedOf("Ribombee"), 5, dex, rng)) {
                if (hm.species == "Galvantula" || hm.species == "Araquanid" ||
                    hm.species == "Masquerain" || hm.species == "Vikavolt" ||
                    hm.species == "Ariados" || hm.species == "Smeargle" ||
                    hm.species == "Kricketune" || hm.species == "Leavanny" ||
                    hm.species == "Spidops") {
                    ++webs;
                }
            }
            for (const auto& hm : battle::sampleHiddenTeam(revealedOf("Ogerpon"), 5, dex, rng)) {
                if (hm.role == "Tera Blast user" || hm.species == "Terapagos") ++teraBlast;
            }
        }
        CHECK(illumise == 0 && webs == 0 && teraBlast == 0);
        // Family weights: Arceus (18 formes) is drawn 3x a plain family —
        // ~0.7% of hidden slots, not the flat family's ~0.23%.
        std::vector<battle::ObservedPokemon> none;
        int arceus = 0, total = 0;
        for (int i = 0; i < 600; ++i) {
            for (const auto& hm : battle::sampleHiddenTeam(none, 5, dex, rng)) {
                ++total;
                if (hm.species.rfind("Arceus", 0) == 0) ++arceus;
            }
        }
        CHECK(total == 3000 && arceus >= 12 && arceus <= 40);
    }

    // --- Step 3 / Phase 2b: weighted worlds. sampleRevealedSet reports the
    // draw's likelihood; sampleWorld multiplies them into the world's
    // RootContext; the MCTS root averages the mixes by them and the readout
    // carries the normalized weights. ---
    {
        // Diancie with Diamond Storm revealed fits both roles: the 4-move
        // Bulky Setup pool contains it for sure (1.0), the 6-move Bulky
        // Attacker pool with probability C(5,3)/C(6,4) = 2/3.
        battle::ObservedPokemon diancie;
        diancie.species = "Diancie";
        diancie.details = "Diancie, L82";
        diancie.moves = {"diamondstorm"};
        std::mt19937 rng(4);
        bool sawSetup = false, sawAttacker = false;
        for (int i = 0; i < 40; ++i) {
            const battle::SampledRevealed r = battle::sampleRevealedSet(diancie, dex, rng);
            if (r.role == "Bulky Setup") {
                sawSetup = true;
                CHECK(std::fabs(r.likelihood - 1.0) < 1e-9);
            } else if (r.role == "Bulky Attacker") {
                sawAttacker = true;
                CHECK(std::fabs(r.likelihood - 2.0 / 3.0) < 1e-9);
            }
        }
        CHECK(sawSetup && sawAttacker);
        // A revealed ability / tera narrows further (1/|abilities|, 1/|tera|).
        battle::ObservedPokemon zard;
        zard.species = "Charizard";
        zard.details = "Charizard, L85";
        zard.moves = {"dragondance"};
        zard.teraType = "Dragon";  // Setup Sweeper lists 2 tera types
        const battle::SampledRevealed rz = battle::sampleRevealedSet(zard, dex, rng);
        CHECK(rz.role == "Setup Sweeper");
        CHECK(std::fabs(rz.likelihood - (4.0 / 5.0) * 0.5) < 1e-9);

        // End to end: a 4-world MCTS decision logs the normalized weights
        // (mean 1) and the world-weighted mix.
        const battle::BattleState state = makeState(
            ">battle-gen9randombattle-ww\n"
            "|player|p1|OurBot|169|\n"
            "|switch|p1a: Us|Garchomp, L80|100/100\n"
            "|switch|p2a: Foe|Diancie, L82|100/100\n"
            "|turn|1\n"
            "|move|p2a: Foe|Diamond Storm|p1a: Us\n"
            "|turn|2\n");
        battle::Request req;
        req.moves.push_back({"earthquake", 16, false});
        req.moves.push_back({"dragonclaw", 16, false});
        req.team.push_back(makeSlot(dex, "Garchomp", 80, {"earthquake", "dragonclaw"}, 100, true));
        req.team.push_back(makeSlot(dex, "Slowbro", 80, {"scald", "slackoff"}, 100, false));
        bot::SmartAgentOptions opts;
        opts.useMcts = true;
        opts.sampleWorlds = 4;
        opts.searchIterations = 200;
        // Which seed draws both Diancie roles depends on the standard library's
        // distributions, so several are tried; each must log consistent weights.
        bool sawUnequalWeights = false;
        for (unsigned seed = 5; seed < 13; ++seed) {
            opts.seed = seed;
            bot::SmartAgent agent(dex, opts);
            CHECK(!agent.choose(req, state).empty());
            const bot::DecisionReadout& r = agent.readout();
            CHECK(r.worldWeights.size() == 4);
            double sum = 0, lo = 1e9, hi = 0;
            for (double w : r.worldWeights) {
                sum += w;
                lo = std::min(lo, w);
                hi = std::max(hi, w);
            }
            CHECK(std::fabs(sum - 4.0) < 1e-9);
            sawUnequalWeights = sawUnequalWeights || hi > lo;  // likelihoods 2/3 vs 1
            for (const auto& row : r.candidates) {
                double mix = 0;
                for (size_t w = 0; w < row.worlds.size(); ++w) {
                    CHECK(row.worlds[w].worldWeight == r.worldWeights[w]);
                    mix += row.worlds[w].mixProb * r.worldWeights[w];
                }
                CHECK(std::fabs(mix - row.mixProb) < 1e-9);
            }
        }
        CHECK(sawUnequalWeights);
    }

    // --- Q5: the ONE sack policy (bot/agent/sack.h). Both former copies are
    // pinned here, including the two divergences the code-quality review
    // found and the behaviour chosen for them:
    //  (a) survivesToMove is the caller's word — a doomed arrival survives
    //      only by outspeeding; a bench candidate that lives the hit counts.
    //  (b) after a sack (sackedBefore) the revenge pass still runs with the
    //      earn filter (choose()'s root behaviour); pickSwitch used to skip
    //      straight to the best revenge candidate.
    {
        using bot::pickSackCandidate;
        using bot::SackCandidate;
        // Ordering: 4x-weak last, >=90% HP preserved, chipper preferred,
        // lowest HP goes.
        std::vector<SackCandidate> sc = {
            {.index = 0, .hp = 95, .chip = 30, .survivesToMove = true},
            {.index = 1, .hp = 40, .chip = 0},
            {.index = 2, .hp = 60, .chip = 20, .survivesToMove = true},
            {.index = 3, .hp = 10, .chip = 50, .fourXWeak = true, .survivesToMove = true},
        };
        const bot::SackPick p = pickSackCandidate(sc, 100, false);
        CHECK(p.pick && p.pick->index == 2 && !p.revengeFallback);
        // (a) a chipper that does NOT survive to move is just fodder: the
        // lower-HP non-chipper goes first.
        sc[2].survivesToMove = false;
        CHECK(pickSackCandidate(sc, 100, false).pick->index == 1);
        // The only answer (chip >= 90% of their HP) is never sacked while an
        // alternative exists.
        sc[1].chip = 95;
        CHECK(pickSackCandidate(sc, 100, false).pick->index == 2);
        // Revenge killers are preserved unless every candidate revenges.
        std::vector<SackCandidate> rev = {
            {.index = 0, .hp = 30, .chip = 5, .revenge = 2},
            {.index = 1, .hp = 50, .chip = 5, .revenge = 1},
        };
        CHECK(pickSackCandidate(rev, 100, false).pick->index == 0);  // lowest HP of the forced
        rev.push_back({.index = 2, .hp = 80, .chip = 0});
        CHECK(pickSackCandidate(rev, 100, false).pick->index == 2);  // the non-revenger goes
        // (b) sackedBefore: the non-revenger does not EARN the turn (chip < 15,
        // slow); a revenge candidate that earns it goes instead of the best
        // revenge falling back — and nobody earning it is the revenge fallback.
        rev[0].chip = 20;
        const bot::SackPick earned = pickSackCandidate(rev, 100, true);
        CHECK(earned.pick->index == 0 && !earned.revengeFallback);
        rev[0].chip = 5;
        const bot::SackPick fb = pickSackCandidate(rev, 100, true);
        CHECK(fb.pick->index == 0 && fb.revengeFallback);  // highest revenge
    }

    // --- Step 7 flags (docs/gates.md): tree replacement, the shared
    // information-set tree and interior RM run the same position through
    // the MCTS stage, deterministically under a seed; all three off is the
    // shipped pipeline (golden-replay pins that byte-for-byte). ---
    {
        const battle::BattleState state = makeState(
            ">battle-gen9randombattle-step7\n"
            "|player|p1|OurBot|169|\n"
            "|switch|p1a: Us|Garchomp, L80|100/100\n"
            "|switch|p2a: Foe|Heatran, L80|100/100\n"
            "|-damage|p2a: Foe|70/100\n"
            "|switch|p2a: Bench|Corviknight, L80|100/100\n"
            "|switch|p2a: Foe|Heatran, L80|70/100\n"
            "|turn|3\n");
        battle::Request req;
        req.moves.push_back({"earthquake", 16, false});
        req.moves.push_back({"dragonclaw", 16, false});
        req.moves.push_back({"swordsdance", 32, false});
        req.team.push_back(
            makeSlot(dex, "Garchomp", 80, {"earthquake", "dragonclaw", "swordsdance"}, 100, true));
        req.team.push_back(makeSlot(dex, "Slowbro", 80, {"scald", "slackoff"}, 100, false));
        req.team.push_back(makeSlot(dex, "Blissey", 80, {"seismictoss"}, 100, false));

        bot::SmartAgentOptions base;
        base.useMcts = true;
        base.sampleWorlds = 4;
        base.searchIterations = 200;
        base.seed = 11;
        base.searchThreads = 1;
        const auto run = [&](const bot::SmartAgentOptions& o) {
            bot::SmartAgent agent(dex, o);
            const std::string choice = agent.choose(req, state);
            const bot::DecisionReadout r = agent.readout();
            CHECK(!choice.empty());
            CHECK(r.stage == bot::Stage::Mcts || r.stage == bot::Stage::MctsMix);
            CHECK(!r.candidates.empty());
            return std::make_pair(choice, r);
        };
        bot::SmartAgentOptions tree = base;
        tree.gates.treeReplacement = true;
        const auto t1 = run(tree), t2 = run(tree);
        CHECK(t1.first == t2.first && t1.second.chosenKey == t2.second.chosenKey);
        CHECK(t1.second.worldIterations == std::vector<int>(4, 200));

        bot::SmartAgentOptions shared = base;
        shared.gates.sharedTree = true;
        const auto s1 = run(shared), s2 = run(shared);
        CHECK(s1.first == s2.first && s1.second.chosenKey == s2.second.chosenKey);
        // One search over the K worlds: the pooled iteration count sits in
        // slot 0 (200 per world x 4), the other slots ran nothing.
        CHECK(s1.second.worldIterations == std::vector<int>({800, 0, 0, 0}));
        double visits = 0;
        for (const auto& c : s1.second.candidates) visits += c.visits;
        CHECK(std::abs(visits - 800.0) < 1e-9);
        bool tablesEqual = s1.second.candidates.size() == s2.second.candidates.size();
        for (size_t i = 0; tablesEqual && i < s1.second.candidates.size(); ++i) {
            tablesEqual = s1.second.candidates[i].key == s2.second.candidates[i].key &&
                          s1.second.candidates[i].visits == s2.second.candidates[i].visits &&
                          s1.second.candidates[i].mixProb == s2.second.candidates[i].mixProb;
        }
        CHECK(tablesEqual);
        // Replicas (search_threads > 1) still total the budget and stay
        // deterministic under the seed.
        bot::SmartAgentOptions sharedT = shared;
        sharedT.searchThreads = 2;
        const auto st1 = run(sharedT), st2 = run(sharedT);
        CHECK(st1.first == st2.first && st1.second.chosenKey == st2.second.chosenKey);
        CHECK(st1.second.worldIterations[0] == 800);

        bot::SmartAgentOptions all = base;
        all.gates.treeReplacement = all.gates.sharedTree = all.gates.interiorRm = true;
        const auto a1 = run(all), a2 = run(all);
        CHECK(a1.first == a2.first && a1.second.chosenKey == a2.second.chosenKey);
    }

    {
        // Both actives fainted: gate_search_replacement still searches, with
        // both replacements open at once, instead of falling to pickSwitch.
        battle::BattleState state = makeState(
            ">battle-gen9randombattle-1\n"
            "|player|p1|OurBot|169|\n"
            "|switch|p1a: Us|Garchomp, L80|100/100\n"
            "|switch|p2a: Skarm|Skarmory, L80|100/100\n"
            "|switch|p2a: Boom|Heatran, L80|100/100\n"
            "|turn|9\n"
            "|faint|p2a: Boom\n"
            "|faint|p1a: Us\n");
        CHECK(state.opponentActive() == nullptr);
        battle::Request req;
        req.forceSwitch = true;
        req.team.push_back(makeSlot(dex, "Garchomp", 80, {"earthquake"}, 0, true));
        req.team.push_back(makeSlot(dex, "Slowbro", 80, {"scald", "slackoff"}, 100, false));
        req.team.push_back(makeSlot(dex, "Magnezone", 80, {"thunderbolt"}, 100, false));
        bot::SmartAgentOptions o;
        o.useMcts = true;
        o.sampleWorlds = 4;
        o.searchIterations = 200;
        o.seed = 11;
        o.searchThreads = 1;
        o.gates.searchReplacement = true;
        bot::SmartAgent agent(dex, o);
        const std::string choice = agent.choose(req, state);
        CHECK(choice == "switch 2" || choice == "switch 3");
        CHECK(agent.readout().reason.rfind("search replacement", 0) == 0);
        CHECK(agent.readout().worldIterations == std::vector<int>(4, 200));
    }

    {
        // Ladder challenge 2733564170 turn 8: Gardevoir had just traced our
        // Volt Absorb, and the bot terastallized into a Thunderbolt.
        battle::BattleState state = makeState(
            ">battle-gen9randombattle-1\n"
            "|player|p1|OurBot|169|\n"
            "|switch|p1a: Us|Thundurus-Therian, L80|100/100\n"
            "|switch|p2a: Gard|Gardevoir, L83, F|100/100\n"
            "|-ability|p2a: Gard|Volt Absorb|Trace|[from] ability: Trace|[of] p1a: Us\n"
            "|turn|8\n");
        battle::Request req;
        req.moves = {{"thunderbolt", 24, false}, {"sludgebomb", 16, false}};
        req.teraType = "Electric";
        req.team.push_back(
            makeSlot(dex, "Thundurus-Therian", 80, {"thunderbolt", "sludgebomb"}, 100, true));
        req.team[0].ability = req.team[0].baseAbility = "voltabsorb";
        req.team[0].teraType = "Electric";
        bot::SmartAgentOptions o;
        o.useMcts = true;
        o.sampleWorlds = 4;
        o.searchIterations = 300;
        o.seed = 5;
        o.searchThreads = 1;
        bot::SmartAgent agent(dex, o);
        CHECK(agent.choose(req, state).rfind("move 2", 0) == 0);
    }

    {
        // Revival Blessing: only the fainted mons are legal picks. Magnezone
        // beats Skarmory; the living Slowbro and the user are never named.
        battle::BattleState state = makeState(
            ">battle-gen9randombattle-1\n"
            "|player|p1|OurBot|169|\n"
            "|switch|p1a: Us|Pawmot, L80|100/100\n"
            "|switch|p2a: Skarm|Skarmory, L80|100/100\n"
            "|turn|9\n");
        battle::Request req;
        req.forceSwitch = true;
        req.reviving = true;
        req.team.push_back(makeSlot(dex, "Pawmot", 80, {"revivalblessing"}, 100, true));
        req.team.push_back(makeSlot(dex, "Slowbro", 80, {"scald", "slackoff"}, 100, false));
        req.team.push_back(makeSlot(dex, "Garchomp", 80, {"earthquake"}, 0, false));
        req.team.push_back(makeSlot(dex, "Magnezone", 80, {"thunderbolt"}, 0, false));
        req.team[0].reviving = true;
        CHECK(req.team[2].fainted() && req.team[3].fainted());
        bot::SmartAgentOptions o;
        o.useMcts = true;
        o.sampleWorlds = 2;
        o.searchIterations = 50;
        o.seed = 3;
        o.searchThreads = 1;
        bot::SmartAgent agent(dex, o);
        CHECK(agent.choose(req, state) == "switch 4");
    }

    return finishSuite("agent");
}
