#pragma once

// The live half of the opponent belief state (master plan Step 7,
// docs/internal/belief-state-2026-08-27.md "Live wiring"): one OpponentBelief per
// opponent mon, owned by BattleState and fed from the same protocol lines
// observe() consumes.
//
//   - reveals / hazards are recomputed from the ObservedPokemon at every
//     |turn| and at every setRequest (the manager's snapshot point), so a
//     decision always reads a belief that matches the entry's reveals;
//   - damage observations come from a |move| of theirs into OUR active
//     followed by the |-damage| on our slot (the defender's exact stats, item
//     and ability from the stored Request; the calc's roll band per
//     hypothesis);
//   - turn order comes from the second |move| of an untainted turn (no
//     switch / drag / |cant| / replace), equal priority, against our EXACT
//     effective speed — the same evidence the manager's Scarf read uses.
// The click term is deliberately NOT applied (the pre-registered live rule:
// it was neutral-to-negative on roles offline).
//
// Nothing here changes play unless `gate_belief` is on (sampleWorld and the
// root pins read it; docs/gates.md). Without a dex attached (setDex) the
// tracker is inert and the state behaves exactly as before.

#include <string>
#include <vector>

#include "battle/opponent_belief.h"
#include "protocol/message.h"

namespace data {
class Dex;
}

namespace battle {

class BattleState;

class BeliefTracker {
public:
    BeliefTracker();
    ~BeliefTracker();
    BeliefTracker(const BeliefTracker&);
    BeliefTracker& operator=(const BeliefTracker&);
    BeliefTracker(BeliefTracker&&) noexcept;
    BeliefTracker& operator=(BeliefTracker&&) noexcept;

    // The dex the beliefs are built from; nullptr (the default) = inert.
    void setDex(const data::Dex* dex) { dex_ = dex; }
    const data::Dex* dex() const { return dex_; }
    bool active() const { return dex_ != nullptr; }

    // Called by BattleState::observe around its own processing: `before`
    // sees the pre-event state (what a damage band / speed read is computed
    // against), `after` the post-event one.
    void beforeObserve(const protocol::Message& msg, const BattleState& state);
    void afterObserve(const protocol::Message& msg, const BattleState& state);
    // A |request| arrived: our exact side is known (HP, speed), and the
    // idempotent channels are refreshed for the decision about to be made.
    void onRequest(const BattleState& state);
    // Recompute the reveal / hazards channels of every revealed mon.
    void refresh(const BattleState& state);

    // The belief of opponentTeam()[index], or nullptr (inert tracker,
    // species without data, index never seen).
    const OpponentBelief* beliefAt(size_t index) const;
    size_t size() const { return beliefs_.size(); }

    // Instrumentation: events fed into the accumulating channels so far.
    int damageEvents() const { return damageEvents_; }
    int turnOrderEvents() const { return turnOrderEvents_; }

private:
    // The belief for opponentTeam()[i], (re)built when the entry's species
    // changed (forme change, Illusion re-attribution) or never existed.
    OpponentBelief* ensure(size_t i, const BattleState& state);
    void flushDamage(const BattleState& state);
    void onMoveLine(const protocol::Message& msg, const BattleState& state);
    void turnOrderRead(const BattleState& state, bool theyFirst, const std::string& firstMove,
                       const std::string& secondMove);
    void resetTurn();
    double ourEffectiveSpeed(const BattleState& state) const;

    const data::Dex* dex_ = nullptr;
    std::vector<OpponentBelief> beliefs_;  // parallel to opponentTeam()
    // Pending damage observation: their |move| into our active, waiting for
    // the |-damage| on our slot (or a -miss / -immune / -crit / next action).
    struct Pending {
        bool live = false;
        size_t attackerIndex = 0;
        DamageObservation obs;
        double hpNow = 0;
        bool sawDamage = false, crit = false;
    } pending_;
    // Our active's live HP % (the request's value, then every condition the
    // server prints on our slot): the hpBefore of a damage observation.
    double ourHp_ = 100;
    std::string ourNick_;  // our active's nickname ("p1a: Nick" -> "Nick")
    // Turn-order bookkeeping (the manager's observeTurnOrder rules).
    int movesThisTurn_ = 0;
    bool turnTainted_ = false;
    bool firstMoverWasOpp_ = false;
    std::string firstMoveId_;
    bool ourActedThisTurn_ = false, ourSwitchedThisTurn_ = false;
    int damageEvents_ = 0, turnOrderEvents_ = 0;
};

// The calc's view of an observed opponent mon: level, species types and
// neutral stats, live boosts / status / HP / tera / typechange, the held
// item and ability as revealed. The TEMPLATE a belief overwrites per
// hypothesis (item, ability, role stats). Shared by the live tracker and the
// offline gate (tools/belief_eval).
calc::Combatant observedCombatant(const ObservedPokemon& mon, const Boosts& boosts,
                                  const data::Dex& dex);

}  // namespace battle
