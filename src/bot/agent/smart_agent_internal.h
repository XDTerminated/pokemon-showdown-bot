#pragma once

// Free helpers shared by the SmartAgent translation units (smart_agent.cpp,
// _threat, _switch, _worlds). Header-inline, stateless; the class's member
// functions live in whichever TU owns their domain.

#include <algorithm>
#include <cmath>
#include <string>
#include <vector>

#include "battle/battle_state.h"
#include "battle/calc.h"
#include "battle/request.h"
#include "bot/agent/sack.h"
#include "bot/decision_readout.h"
#include "bot/search/mcts.h"
#include "bot/search/search_internal.h"
#include "data/dex.h"

namespace bot {

using battle::calc::Combatant;
using battle::calc::DamageContext;
using battle::calc::DamageEstimate;
// One definition of the list helpers, shared with the search TUs.
using search::contains;
using search::hasType;

// Does `ours` move before `theirs` at the root (each side's Tailwind, the
// field's weather / terrain)? Ties are NOT outspeeding. Callers apply
// Sticky Web to a bench arrival before asking.
inline bool outspeedsAtRoot(const Combatant& ours, const Combatant& theirs,
                            const battle::BattleState& state) {
    return battle::calc::effectiveSpeed(ours, state.ourConditions().tailwind,
                                        data::weatherFromName(state.weather()),
                                        data::terrainFromName(state.terrain())) >
           battle::calc::effectiveSpeed(theirs, state.opponentConditions().tailwind,
                                        data::weatherFromName(state.weather()),
                                        data::terrainFromName(state.terrain()));
}

inline int countRemaining(const std::vector<battle::TeamSlot>& team) {
    int alive = 0;
    for (const auto& s : team) {
        if (!s.fainted()) ++alive;
    }
    return alive;
}

inline double slotHpPercent(const battle::TeamSlot& slot) {
    return slot.maxHp() > 0 ? slot.currentHp() * 100.0 / slot.maxHp() : 100.0;
}

// Fainted mons on each side at the root (DamageContext::attackerFallen —
// Supreme Overlord's 1 + 0.1 per fallen teammate).
inline int fallenCount(const std::vector<battle::TeamSlot>& team) {
    return static_cast<int>(team.size()) - countRemaining(team);
}
inline int fallenCount(const std::vector<battle::ObservedPokemon>& team) {
    int n = 0;
    for (const auto& m : team) {
        if (m.fainted) ++n;
    }
    return n;
}

// Sticky Web takes -1 Spe off a grounded, non-Boots switch-in. The sim
// already models this; agent-side speed comparisons for BENCH mons (revenge
// ranking, switch outspeed bonus) must price it too.
inline void applyStickyWebOnEntry(Combatant& c, const battle::SideConditions& ourSide) {
    if (ourSide.stickyWeb && battle::calc::isGroundedMon(c) && c.item != "heavydutyboots") {
        c.boosts.spe = std::max(-6, c.boosts.spe - 1);
    }
}

// Protean / Libero incoming worst-case: until the once-per-switch-in type
// change is burned (no live typechange override yet), whichever move the user
// clicks next arrives with fresh STAB — so each candidate move is priced with
// the attacker typed as that move. No-op for other abilities, terastallized
// attackers (tera locks the typing), and typeless moves.
inline void applyProteanType(Combatant& attacker, const battle::ObservedPokemon& mon,
                             const data::MoveData& move) {
    if (attacker.ability != "protean" && attacker.ability != "libero") return;
    if (!mon.typesOverride.empty() || attacker.teraType != data::Type::None ||
        move.type == data::Type::None) {
        return;
    }
    attacker.types = {move.type};
}

// The per-world root tables of a search, for the decision log.
void fillMctsTable(DecisionReadout& out,
                   const std::vector<std::vector<mcts::PolicyEntry>>& policies,
                   const std::vector<unsigned>& seeds, const std::vector<int>& iterations,
                   const std::vector<double>& weights);

}  // namespace bot
