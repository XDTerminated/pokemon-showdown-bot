#pragma once

#include <random>
#include <string>
#include <vector>

#include "battle/battle_state.h"
#include "battle/calc.h"
#include "battle/opponent_model.h"
#include "battle/request.h"
#include "data/dex.h"

namespace bot {

// Heuristic agent built from the randbats strategy research (poke-env
// SimpleHeuristicsPlayer gates, poke-engine evaluator weights, foul-play's
// set inference, Smogon randbats guides). One ply, no search tree.
//
// Switching is decided by the KO race: expected turns for us to KO them vs
// them to KO us (worst case over their still-possible sets, items and
// abilities included), with entry damage + hazard chip charged to switch-ins.
class SmartAgent {
public:
    // useMcts: decide via MCTS over sampled opponent worlds (round-1 engine);
    // otherwise depth-limited maximin.
    SmartAgent(const data::Dex& dex, int searchDepth, bool useMcts = false,
               int searchTimeMs = 2500, int sampleWorlds = 4);

    // Same contract as the other agents: "/choose" payload, "" for wait.
    std::string choose(const battle::Request& req, const battle::BattleState& state);

    // One-line rationale for the most recent choice (for decision logging).
    const std::string& lastDecision() const { return lastDecision_; }

private:
    struct MoveEval {
        size_t index = 0;
        const battle::MoveOption* option = nullptr;
        const data::MoveData* data = nullptr;
        battle::calc::DamageEstimate damage;  // worst case over their possible abilities/items
        double score = 0;
    };

    // Damage the opponent's active can do to `target` this turn.
    struct Threat {
        double maxPercent = 0;       // worst case over possible sets/items/abilities
        double expectedPercent = 0;  // expected roll of that worst-case config
        // Probability-weighted expected damage over the possible-move union:
        // revealed moves count in full, unrevealed union moves are discounted
        // by the chance they're actually in the 4-move set. This is the
        // "will it die on arrival" number — worst-casing over the whole union
        // marked EVERY candidate doomed vs boosted opponents, which used to
        // disable the switch veto entirely.
        double typicalPercent = 0;
    };

    battle::calc::Combatant ourCombatant(const battle::TeamSlot& slot,
                                         const battle::BattleState& state, bool active) const;
    battle::calc::Combatant opponentCombatant(const battle::ObservedPokemon& mon,
                                              const battle::BattleState& state,
                                              const battle::PredictedSet& predicted) const;
    // targetSwitchingIn: the hit lands on a switch-in (Stakeout doubles it).
    Threat opponentThreat(const battle::ObservedPokemon& opp, const battle::TeamSlot& target,
                          const battle::BattleState& state,
                          bool targetSwitchingIn = false) const;
    // Our damage with `move`, pessimistic over the defender's possible abilities/items.
    battle::calc::DamageEstimate ourDamage(const battle::calc::Combatant& attacker,
                                           const battle::ObservedPokemon& opp,
                                           const battle::BattleState& state,
                                           const data::MoveData& move) const;
    // Expected % (of target max HP) of the best accuracy-weighted attack from `slot`.
    double bestAttackFrom(const battle::TeamSlot& slot, const battle::ObservedPokemon& opp,
                          const battle::BattleState& state) const;
    // Revenge-kill capability of `slot` vs the opponent's active: +60 when it
    // outspeeds and its best expected attack covers their current HP, +45 when
    // a priority damaging move does. ADDED to the normal switch score (chip +
    // speed), never replacing it.
    int revengeBonus(const battle::TeamSlot& slot, const battle::ObservedPokemon& opp,
                     const battle::BattleState& state) const;
    // Agent-side mirror of the evaluator's sweep census: OHKO/2HKO stakes over
    // our living mons, boost-scaled, gated by the threat's own survivability
    // (HP/60, floor 0.15) and soft-saturated at 200*raw/(raw+200). The single
    // definition of "sweeper" for the all-doomed scored-sack branches (> 80
    // fires them — which now requires a reasonably healthy threat).
    double sweepPenalty(const battle::ObservedPokemon& opp,
                        const std::vector<battle::TeamSlot>& team,
                        const battle::BattleState& state) const;
    double hazardEntryCost(const battle::TeamSlot& slot,
                           const battle::BattleState& state) const;
    std::string pickSwitch(const battle::Request& req, const battle::BattleState& state);

    const data::Dex& dex_;
    std::mt19937 rng_;
    int searchDepth_;
    bool useMcts_;
    int searchTimeMs_;
    int sampleWorlds_;
    int turnsSinceSwitch_ = 99;
    std::string lastDecision_;
};

}  // namespace bot
