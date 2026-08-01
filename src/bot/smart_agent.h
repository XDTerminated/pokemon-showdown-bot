#pragma once

#include <random>
#include <string>
#include <vector>

#include "battle/battle_state.h"
#include "battle/calc.h"
#include "battle/request.h"
#include "data/dex.h"

namespace bot {

// Heuristic agent built from the randbats strategy research (poke-env
// SimpleHeuristicsPlayer gates, poke-engine evaluator weights, foul-play's
// set inference, Smogon randbats guides). One ply, no search tree:
//
//   1. Guaranteed KO while outspeeding (or surviving) -> take it.
//   2. Slower + they can KO us + we have a priority KO -> priority move.
//   3. Bad matchup + a good switch exists -> switch (with anti-loop guards).
//   4. Hazards early, removal when our side is contaminated.
//   5. Setup at full HP in a winning matchup; recovery when it net-gains;
//      status when it beats attacking.
//   6. Otherwise: damage-maximizing move, accuracy-weighted, risk-discounted,
//      random pick within 75% of the best score.
//   Tera: when it converts a non-KO into a KO, or on our last Pokemon.
class SmartAgent {
public:
    explicit SmartAgent(const data::Dex& dex);

    // Same contract as the other agents: "/choose" payload, "" for wait.
    std::string choose(const battle::Request& req, const battle::BattleState& state);

private:
    struct MoveEval {
        size_t index = 0;
        const battle::MoveOption* option = nullptr;
        const data::MoveData* data = nullptr;
        battle::calc::DamageEstimate damage;
        double score = 0;
    };

    battle::calc::Combatant ourCombatant(const battle::TeamSlot& slot,
                                         const battle::BattleState& state, bool active) const;
    battle::calc::Combatant opponentCombatant(const battle::ObservedPokemon& mon,
                                              const battle::BattleState& state) const;
    // Worst-case % of OUR max HP the opponent's (possibly unrevealed) moves deal us.
    double opponentThreat(const battle::ObservedPokemon& opp, const battle::TeamSlot& target,
                          const battle::BattleState& state) const;
    double matchupScore(const battle::TeamSlot& slot, const battle::ObservedPokemon& opp,
                        const battle::BattleState& state) const;
    double hazardEntryCost(const battle::TeamSlot& slot,
                           const battle::BattleState& state) const;
    std::string pickSwitch(const battle::Request& req, const battle::BattleState& state,
                           bool forced);

    const data::Dex& dex_;
    std::mt19937 rng_;
    std::string lastSwitchRoomTag_;  // crude anti-ping-pong: room|turnCount marker
    int turnsSinceSwitch_ = 99;
};

}  // namespace bot
