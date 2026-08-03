#include "bot/decision_log.h"

#include <algorithm>

#include <nlohmann/json.hpp>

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

void DecisionLog::write(const std::string& line, bool flush) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!out_.is_open()) out_.open(path_, std::ios::app);
    if (!out_.is_open()) return;  // unwritable working dir: logging is best-effort
    out_ << line << '\n';
    if (flush) out_.flush();
}

void DecisionLog::logDecision(const std::string& battleId, const battle::Request& req,
                              const battle::BattleState& state, const std::string& choice,
                              const std::string& reason, double searchValue,
                              double searchDelta, bool teraProposed,
                              const std::string& teraClause, double threatTypical,
                              double threatMax, double pwin) {
    nlohmann::json j;
    j["type"] = "decision";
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
    const int hidden =
        std::max(0, 6 - static_cast<int>(state.opponentTeam().size()));
    j["ourAlive"] = ourAlive;
    j["oppAlive"] = oppAlive + hidden;  // unrevealed mons are alive by definition
    j["hidden"] = hidden;
    j["hazards"] = {{"our", hazardsJson(state.ourConditions())},
                    {"opp", hazardsJson(state.opponentConditions())}};
    j["weather"] = state.weather();
    j["terrain"] = state.terrain();
    j["choice"] = choice;
    j["reason"] = reason;
    j["v"] = searchValue;
    j["d"] = searchDelta;
    j["ourTeraUsed"] = ourTeraUsed;
    j["oppTeraUsed"] = oppTeraUsed;
    // Tera gate audit trail + switch-threat calibration data.
    j["teraProposed"] = teraProposed;
    j["teraClause"] = teraClause;
    j["threatTypical"] = threatTypical;
    j["threatMax"] = threatMax;
    // Calibrated win probability at the decision (win_prob.h); -1 = no context.
    j["pwin"] = pwin;
    write(j.dump(), /*flush=*/false);
}

void DecisionLog::logResult(const std::string& battleId, const std::string& result) {
    const nlohmann::json j{{"type", "result"}, {"battle", battleId}, {"result", result}};
    write(j.dump(), /*flush=*/true);  // once per battle: labels must survive a crash
}

}  // namespace bot
