#include "bot/decision_log.h"

#include <algorithm>

#include <nlohmann/json.hpp>

#include "bot/eval/win_prob.h"

namespace bot {

namespace {

int slotHpPercent(const battle::TeamSlot& s) {
    if (s.fainted()) return 0;
    return s.maxHp() > 0 ? s.currentHp() * 100 / s.maxHp() : 100;
}

nlohmann::json boostsJson(const battle::Boosts& b) {
    return {{"atk", b.atk}, {"def", b.def}, {"spa", b.spa}, {"spd", b.spd}, {"spe", b.spe}};
}

nlohmann::json hazardsJson(const battle::SideConditions& c) {
    return {{"sr", c.stealthRock},
            {"spikes", c.spikes},
            {"tspikes", c.toxicSpikes},
            {"web", c.stickyWeb}};
}

}  // namespace

DecisionLog::DecisionLog(std::string path) : path_(std::move(path)) {}

const char* toString(Stage s) {
    switch (s) {
        case Stage::Wait:
            return "wait";
        case Stage::TeamPreview:
            return "teamPreview";
        case Stage::Bailout:
            return "bailout";
        case Stage::Recharge:
            return "recharge";
        case Stage::Opening:
            return "opening";
        case Stage::Forced:
            return "forced";
        case Stage::GuaranteedKO:
            return "gko";
        case Stage::PriorityFinisher:
            return "priorityFinisher";
        case Stage::SackHold:
            return "sackHold";
        case Stage::SackRevenge:
            return "sackRevenge";
        case Stage::Sack:
            return "sack";
        case Stage::SwitchPick:
            return "switchPick";
        case Stage::Endgame1v1:
            return "endgame1v1";
        case Stage::EndgameChanceFree:
            return "endgameChanceFree";
        case Stage::Mcts:
            return "mcts";
        case Stage::MctsMix:
            return "mctsMix";
        case Stage::Maximin:
            return "maximin";
        case Stage::Fallback:
            return "fallback";
    }
    return "?";
}

void DecisionLog::write(const std::string& line) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!out_.is_open()) out_.open(path_, std::ios::app);
    if (!out_.is_open()) return;  // unwritable working dir: logging is best-effort
    out_ << line << '\n';
    out_.flush();  // never leave a torn line behind a crash
}

void DecisionLog::logDecision(const std::string& battleId, const battle::Request& req,
                              const battle::BattleState& state, const std::string& choice,
                              const DecisionReadout& r) {
    nlohmann::json j;
    j["type"] = "decision";
    j["schema"] = 2;
    j["battle"] = battleId;
    j["turn"] = state.turn();

    int ourAlive = 0;
    bool ourTeraUsed = false;
    for (const auto& slot : req.team) {
        if (!slot.fainted()) ++ourAlive;
        if (slot.terastallized) ourTeraUsed = true;
        if (slot.active) {
            j["our"] = {{"species", slot.speciesName()},
                        {"hp", slotHpPercent(slot)},
                        {"status", slot.statusToken()},
                        {"boosts", boostsJson(state.ourBoosts())},
                        {"tera", slot.terastallized}};
        }
    }
    int oppAlive = 0;
    bool oppTeraUsed = false;
    for (const auto& mon : state.opponentTeam()) {
        if (!mon.fainted) ++oppAlive;
        if (!mon.teraType.empty()) oppTeraUsed = true;
    }
    if (const battle::ObservedPokemon* opp = state.opponentActive()) {
        j["opp"] = {{"species", opp->species},
                    {"hp", opp->hpPercent()},
                    {"status", opp->status},
                    {"boosts", boostsJson(state.opponentBoosts())},
                    {"tera", !opp->teraType.empty()}};
    }
    const int hidden = std::max(0, 6 - static_cast<int>(state.opponentTeam().size()));
    j["ourAlive"] = ourAlive;
    j["oppAlive"] = oppAlive + hidden;  // unrevealed mons are alive by definition
    j["hidden"] = hidden;
    j["hazards"] = {{"our", hazardsJson(state.ourConditions())},
                    {"opp", hazardsJson(state.opponentConditions())}};
    // The calibration feature (win_prob.h hazardScore), emitted here so the
    // Python side never re-derives it.
    j["hazOur"] = hazardScore(state.ourConditions());
    j["hazOpp"] = hazardScore(state.opponentConditions());
    j["weather"] = state.weather();
    j["terrain"] = state.terrain();
    j["choice"] = choice;
    j["stage"] = toString(r.stage);
    j["reason"] = r.reason;
    // null (not 0) when no search ran: a shortcut row has no root value.
    if (r.v)
        j["v"] = *r.v;
    else
        j["v"] = nullptr;
    if (r.d)
        j["d"] = *r.d;
    else
        j["d"] = nullptr;
    j["ourTeraUsed"] = ourTeraUsed;
    j["oppTeraUsed"] = oppTeraUsed;
    // Tera gate audit trail + switch-threat calibration data.
    j["teraProposed"] = r.teraProposed;
    j["teraClause"] = r.teraClause;
    j["threatTypical"] = r.threatTypical;
    j["threatMax"] = r.threatMax;
    // Calibrated win probability at the decision (win_prob.h); -1 = no context.
    j["pwin"] = r.pwin;
    j["mixedPick"] = r.mixedPick;
    // The search root candidate table (empty for shortcut rows).
    nlohmann::json rows = nlohmann::json::array();
    for (const auto& c : r.candidates) {
        nlohmann::json worlds = nlohmann::json::array();
        for (const auto& w : c.worlds) {
            worlds.push_back({{"visits", w.visits},
                              {"avgScore", w.avgScore},
                              {"mixProb", w.mixProb},
                              {"worldWeight", w.worldWeight}});
        }
        rows.push_back({{"key", c.key},
                        {"visits", c.visits},
                        {"mixProb", c.mixProb},
                        {"avgScore", c.avgScore},
                        {"worlds", std::move(worlds)}});
    }
    j["candidates"] = std::move(rows);
    j["chosen"] = r.chosenKey;
    j["worldSeeds"] = r.worldSeeds;
    j["worldIterations"] = r.worldIterations;
    j["worldWeights"] = r.worldWeights;
    // Step 7: the revealed opponent mons' sampled sets per world (empty
    // until the live half fills DecisionReadout::worldSets).
    nlohmann::json sets = nlohmann::json::array();
    for (const auto& world : r.worldSets) {
        nlohmann::json mons = nlohmann::json::array();
        for (const auto& s : world) {
            mons.push_back({{"species", s.species},
                            {"role", s.role},
                            {"item", s.item},
                            {"ability", s.ability}});
        }
        sets.push_back(std::move(mons));
    }
    j["worldSets"] = std::move(sets);
    j["vetoedSwitches"] = r.vetoedSwitches;
    write(j.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace));
}

void DecisionLog::logResult(const std::string& battleId, const std::string& result) {
    const nlohmann::json j{{"type", "result"}, {"battle", battleId}, {"result", result}};
    write(j.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace));
}

}  // namespace bot
