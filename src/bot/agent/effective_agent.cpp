#include "bot/agent/effective_agent.h"

#include <vector>

namespace bot {

namespace {

bool isAttacking(const data::MoveData* move) {
    return move && move->category != data::MoveCategory::Status && move->basePower > 0;
}

}  // namespace

EffectiveAgent::EffectiveAgent(const data::Dex& dex) : dex_(dex), rng_(std::random_device{}()) {}

std::vector<std::string> EffectiveAgent::opponentTypes(const battle::BattleState& state) const {
    const battle::ObservedPokemon* opp = state.opponentActive();
    if (!opp) return {};
    if (!opp->teraType.empty()) return {opp->teraType};  // tera replaces both types
    const data::Species* species = dex_.species(opp->species);
    return species ? species->types : std::vector<std::string>{};
}

double EffectiveAgent::bestEffectiveness(const std::vector<std::string>& moveIds,
                                         const std::vector<std::string>& defenderTypes) const {
    double best = 0.0;
    for (const auto& id : moveIds) {
        const data::MoveData* move = dex_.move(id);
        if (!isAttacking(move)) continue;
        best = std::max(best, dex_.effectiveness(move->type, defenderTypes));
    }
    return best;
}

std::string EffectiveAgent::choose(const battle::Request& req,
                                   const battle::BattleState& state) {
    if (req.wait) return "";

    const std::vector<std::string> oppTypes = opponentTypes(state);

    if (req.forceSwitch) {
        // Best matchup on the bench; unknown opponent -> everyone scores 0 -> first pick.
        double bestScore = -1.0;
        std::vector<size_t> best;
        for (size_t i = 0; i < req.team.size(); ++i) {
            const auto& slot = req.team[i];
            if (slot.active || slot.fainted()) continue;
            double score = bestEffectiveness(slot.moves, oppTypes);
            if (score > bestScore) {
                bestScore = score;
                best = {i};
            } else if (score == bestScore) {
                best.push_back(i);
            }
        }
        if (best.empty()) return "default";
        size_t pick = best[std::uniform_int_distribution<size_t>(0, best.size() - 1)(rng_)];
        return "switch " + std::to_string(pick + 1);
    }

    if (req.moves.empty()) return "default";  // team preview or oddity

    // Our active mon's types, for STAB tie-breaks.
    std::vector<std::string> ourTypes;
    for (const auto& slot : req.team) {
        if (slot.active) {
            if (const data::Species* s = dex_.species(slot.speciesName())) ourTypes = s->types;
            break;
        }
    }

    // Score usable attacking moves: effectiveness first, then STAB-adjusted power.
    double bestEff = -1.0;
    double bestPower = -1.0;
    std::vector<size_t> bestMoves;
    for (size_t i = 0; i < req.moves.size(); ++i) {
        const auto& option = req.moves[i];
        if (option.disabled || option.pp <= 0) continue;
        const data::MoveData* move = dex_.move(option.id);
        if (!isAttacking(move)) continue;

        double eff = dex_.effectiveness(move->type, oppTypes);
        double power = move->basePower;
        for (const auto& t : ourTypes) {
            if (t == move->type) power *= 1.5;  // STAB
        }
        if (eff > bestEff || (eff == bestEff && power > bestPower)) {
            bestEff = eff;
            bestPower = power;
            bestMoves = {i};
        } else if (eff == bestEff && power == bestPower) {
            bestMoves.push_back(i);
        }
    }

    // No super-effective hit here, but a teammate has one? Go get it.
    if (bestEff < 2.0 && !req.trapped && !oppTypes.empty()) {
        double bestBench = bestEff;
        std::vector<size_t> benchPicks;
        for (size_t i = 0; i < req.team.size(); ++i) {
            const auto& slot = req.team[i];
            if (slot.active || slot.fainted()) continue;
            double score = bestEffectiveness(slot.moves, oppTypes);
            if (score >= 2.0 && score > bestBench) {
                bestBench = score;
                benchPicks = {i};
            } else if (score >= 2.0 && score == bestBench) {
                benchPicks.push_back(i);
            }
        }
        if (!benchPicks.empty()) {
            size_t pick =
                benchPicks[std::uniform_int_distribution<size_t>(0, benchPicks.size() - 1)(rng_)];
            return "switch " + std::to_string(pick + 1);
        }
    }

    if (!bestMoves.empty()) {
        size_t pick = bestMoves[std::uniform_int_distribution<size_t>(0, bestMoves.size() - 1)(rng_)];
        return "move " + std::to_string(pick + 1);
    }

    // Only status moves usable: pick one at random.
    std::vector<size_t> usable;
    for (size_t i = 0; i < req.moves.size(); ++i) {
        if (!req.moves[i].disabled && req.moves[i].pp > 0) usable.push_back(i);
    }
    if (usable.empty()) return "default";
    size_t pick = usable[std::uniform_int_distribution<size_t>(0, usable.size() - 1)(rng_)];
    return "move " + std::to_string(pick + 1);
}

}  // namespace bot
