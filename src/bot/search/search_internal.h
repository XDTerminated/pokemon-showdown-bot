#pragma once

// Small helpers shared by search.cpp (evaluation / action selection) and
// search_sim.cpp (the turn simulator). Header-inline so the split TUs share
// ONE definition; everything else in either TU stays in its own anonymous
// namespace. Do not add state here.

#include <algorithm>
#include <string>
#include <vector>

#include "battle/calc.h"
#include "bot/search/search.h"
#include "data/dex.h"

namespace bot::search {

inline bool hasType(const std::vector<std::string>& types, const std::string& t) {
    return std::find(types.begin(), types.end(), t) != types.end();
}

// SR entry damage as % of max HP; also used by applySwitch so the search's
// switch costs agree with the evaluator.
inline double stealthRockDamage(const SimMon& m, const data::Dex& dex) {
    if (m.c.item == "heavydutyboots" || m.c.ability == "magicguard") return 0;
    return 12.5 * dex.effectiveness("Rock", m.c.types);
}

inline bool isGrounded(const SimMon& m) {
    return !hasType(m.c.types, "Flying") && m.c.ability != "levitate" &&
           m.c.item != "airballoon";
}

// The target's defensive typing (tera replaces the originals entirely).
inline std::vector<std::string> effectiveTypes(const battle::calc::Combatant& c) {
    return c.teraType.empty() ? c.types : std::vector<std::string>{c.teraType};
}

// `move` is the move CARRYING the status (the status move itself, or the
// damaging move whose secondary it is): a status move that respects type
// immunity is blanked by the type chart for its OWN type — Thunder Wave is
// Electric and fails into Ground types, tera included (audit: T-Wave clicked
// into a tera-Ground repeatedly).
inline bool statusImmune(const SimMon& target, const data::MoveData& move,
                  const std::string& st, const data::Dex& dex) {
    const std::vector<std::string> types = effectiveTypes(target.c);
    if (move.respectsTypeImmunity && dex.effectiveness(move.type, types) == 0.0) {
        return true;
    }
    if ((st == "psn" || st == "tox") &&
        (hasType(types, "Poison") || hasType(types, "Steel"))) {
        return true;
    }
    if (st == "brn" && hasType(types, "Fire")) return true;
    if (st == "par" && hasType(types, "Electric")) return true;
    return false;
}

inline int clampStage(int v) {
    return std::clamp(v, -6, 6);
}

// Move priority including conditional boosts: Prankster (+1 status), Gale
// Wings (+1 Flying at full HP), Triage (+3 heal-flagged, drain moves
// included), Grassy Glide (+1 in grassy terrain). Shared by the simulator's
// turn ordering and the 1v1 solver's race checks so both agree on who moves
// first — the solver's chance-free speed-race exemption depends on it.
inline double movePriorityOf(const SimMon& user, const data::MoveData& m,
                             const std::string& moveId, const std::string& terrain) {
    double p = m.priority;
    if (user.c.ability == "prankster" && m.category == data::MoveCategory::Status) {
        p += 1;
    } else if (user.c.ability == "galewings" && m.type == "Flying" &&
               user.c.hpPercent >= 100) {
        p += 1;
    } else if (user.c.ability == "triage" && m.heals) {
        p += 3;
    }
    if (moveId == "grassyglide" && terrain == "grassyterrain") p += 1;
    return p;
}

inline bool contains(const std::vector<std::string>& list, const std::string& v) {
    return std::find(list.begin(), list.end(), v) != list.end();
}

}  // namespace bot::search
