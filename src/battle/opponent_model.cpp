#include "battle/opponent_model.h"

#include <algorithm>

#include "util/ids.h"

namespace battle {

namespace {

void addUnique(std::vector<std::string>& list, const std::string& value) {
    if (std::find(list.begin(), list.end(), value) == list.end()) list.push_back(value);
}

bool contains(const std::vector<std::string>& list, const std::string& value) {
    return std::find(list.begin(), list.end(), value) != list.end();
}

// Role lists hold display names; compare by id.
bool containsId(const std::vector<std::string>& displayNames, const std::string& id) {
    for (const auto& name : displayNames) {
        if (util::toId(name) == id) return true;
    }
    return false;
}

bool roleCompatible(const data::RandbatsRole& role, const ObservedPokemon& mon) {
    for (const auto& moveId : mon.moves) {
        if (!contains(role.moves, moveId)) return false;  // role.moves already ids
    }
    if (!mon.ability.empty() && !containsId(role.abilities, mon.ability)) return false;
    const std::string& itemId = !mon.item.empty() ? mon.item : mon.lastItem;
    if (!itemId.empty() && !containsId(role.items, itemId)) return false;
    if (!mon.teraType.empty() && !contains(role.teraTypes, mon.teraType)) return false;
    return true;
}

}  // namespace

PredictedSet predictSet(const ObservedPokemon& mon, const data::Dex& dex) {
    PredictedSet predicted;
    predicted.level = mon.level();

    const data::RandbatsSet* set = dex.randbats(mon.species);
    if (set) {
        if (set->level > 0) predicted.level = set->level;
        for (const auto& role : set->roles) {
            if (!roleCompatible(role, mon)) continue;
            for (const auto& m : role.moves) addUnique(predicted.possibleMoves, m);
            for (const auto& i : role.items) addUnique(predicted.possibleItems, util::toId(i));
            for (const auto& a : role.abilities) {
                addUnique(predicted.possibleAbilities, util::toId(a));
            }
            for (const auto& t : role.teraTypes) addUnique(predicted.possibleTeraTypes, t);
        }
    }

    // Every role got filtered out (stale data / unusual set) or species unknown:
    // trust what we've actually seen.
    if (predicted.possibleMoves.empty()) predicted.possibleMoves = mon.moves;
    if (!mon.ability.empty()) predicted.possibleAbilities = {mon.ability};
    if (!mon.item.empty()) predicted.possibleItems = {mon.item};
    if (!mon.teraType.empty()) predicted.possibleTeraTypes = {mon.teraType};
    return predicted;
}

}  // namespace battle
