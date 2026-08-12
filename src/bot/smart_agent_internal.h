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
#include "data/dex.h"

namespace bot {

using battle::calc::Combatant;
using battle::calc::DamageContext;
using battle::calc::DamageEstimate;

inline bool hasType(const std::vector<std::string>& types, const std::string& t) {
    return std::find(types.begin(), types.end(), t) != types.end();
}

inline bool contains(const std::vector<std::string>& list, const std::string& v) {
    return std::find(list.begin(), list.end(), v) != list.end();
}

inline int countRemaining(const std::vector<battle::TeamSlot>& team) {
    int alive = 0;
    for (const auto& s : team) {
        if (!s.fainted()) ++alive;
    }
    return alive;
}

inline int turnsToKO(double hpPercent, double damagePerTurn) {
    if (damagePerTurn < 1) return 99;
    return static_cast<int>(std::ceil(hpPercent / damagePerTurn));
}

inline double slotHpPercent(const battle::TeamSlot& slot) {
    return slot.maxHp() > 0 ? slot.currentHp() * 100.0 / slot.maxHp() : 100.0;
}

// Sticky Web takes -1 Spe off a grounded, non-Boots switch-in. The sim
// already models this; agent-side speed comparisons for BENCH mons (revenge
// ranking, switch outspeed bonus) must price it too.
inline void applyStickyWebOnEntry(Combatant& c, const battle::SideConditions& ourSide) {
    if (ourSide.stickyWeb && battle::calc::isGroundedMon(c) &&
        c.item != "heavydutyboots") {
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
    if (!mon.typesOverride.empty() || !attacker.teraType.empty() || move.type.empty()) {
        return;
    }
    attacker.types = {move.type};
}

// Abilities that block a non-volatile status.
inline bool abilityBlocksStatus(const std::string& ability, const std::string& status) {
    if (ability == "comatose" || ability == "purifyingsalt" || ability == "shieldsdown") {
        return true;
    }
    if (status == "par" && ability == "limber") return true;
    if (status == "brn" && (ability == "waterveil" || ability == "thermalexchange" ||
                            ability == "waterbubble")) {
        return true;
    }
    if ((status == "psn" || status == "tox") &&
        (ability == "immunity" || ability == "poisonheal")) {
        return true;
    }
    if (status == "slp" && (ability == "insomnia" || ability == "vitalspirit" ||
                            ability == "sweetveil")) {
        return true;
    }
    return false;
}

}  // namespace bot
