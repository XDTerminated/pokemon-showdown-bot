#pragma once

#include <random>
#include <string>

#include "battle/battle_state.h"
#include "battle/request.h"
#include "data/dex.h"

namespace bot {

// V1 tactical agent: hit the opponent's active Pokémon super-effectively.
//  - Pick the best usable attacking move by type effectiveness
//    (ties broken by base power, STAB included).
//  - If nothing is super-effective and a benched teammate has a
//    super-effective move, switch to it (unless trapped).
//  - Forced switches pick the bench mon with the best matchup.
class EffectiveAgent {
public:
    explicit EffectiveAgent(const data::Dex& dex);

    // Same contract as RandomAgent::choose: "/choose" payload or "" for wait.
    std::string choose(const battle::Request& req, const battle::BattleState& state);

private:
    // Best effectiveness multiplier any of `moveIds` achieves vs the defender.
    double bestEffectiveness(const std::vector<std::string>& moveIds,
                             const std::vector<std::string>& defenderTypes) const;
    std::vector<std::string> opponentTypes(const battle::BattleState& state) const;

    const data::Dex& dex_;
    std::mt19937 rng_;
};

}  // namespace bot
