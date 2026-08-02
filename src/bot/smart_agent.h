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

    // Revenge-kill capability of `slot` vs the opponent's active: +60 when it
    // outspeeds and its best expected attack covers their current HP, +45 when
    // a priority damaging move does, +35 (bulk revenge) when it survives the
    // typical incoming hit with >5% margin after hazards AND its best attack
    // still covers their HP. ADDED to the normal switch score (chip + speed),
    // never replacing it. Public for tests.
    int revengeBonus(const battle::TeamSlot& slot, const battle::ObservedPokemon& opp,
                     const battle::BattleState& state) const;
    // Agent-side mirror of the evaluator's sweep census: OHKO fees each living
    // teammate's full stake (30 + HP), a 2HKO 45% of it; boosts scale the
    // total (0.45 floor, +0.15 per offensive stage, capped 1.0) and a
    // survivability gate scales it by the threat's own HP (HP/60, floor 0.15).
    // No cap and no soft-saturation — sweeps are charged against real
    // material. The single definition of "sweeper" for the all-doomed scored-
    // sack branches (> 80 fires them). Public for tests.
    double sweepPenalty(const battle::ObservedPokemon& opp,
                        const std::vector<battle::TeamSlot>& team,
                        const battle::BattleState& state) const;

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
