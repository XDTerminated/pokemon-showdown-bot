#include "battle/opponent_model.h"

#include <algorithm>
#include <random>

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
        bool firstRole = true;
        bool anyNonFourPool = false;
        for (const auto& role : set->roles) {
            if (!roleCompatible(role, mon)) continue;
            for (const auto& m : role.moves) addUnique(predicted.possibleMoves, m);
            for (const auto& i : role.items) addUnique(predicted.possibleItems, util::toId(i));
            for (const auto& a : role.abilities) {
                addUnique(predicted.possibleAbilities, util::toId(a));
            }
            for (const auto& t : role.teraTypes) addUnique(predicted.possibleTeraTypes, t);
            // Guaranteed moves: the intersection across compatible roles — but
            // role.moves is the POOL the generator draws 4 from, so a role only
            // pins its moves with certainty when the pool is exactly 4.
            if (role.moves.size() != 4) {
                anyNonFourPool = true;
                continue;
            }
            if (firstRole) {
                predicted.guaranteedMoves = role.moves;
                firstRole = false;
            } else {
                predicted.guaranteedMoves.erase(
                    std::remove_if(predicted.guaranteedMoves.begin(),
                                   predicted.guaranteedMoves.end(),
                                   [&role](const std::string& m) {
                                       return !contains(role.moves, m);
                                   }),
                    predicted.guaranteedMoves.end());
            }
        }
        // Any compatible role whose pool isn't exactly 4 means they might be
        // running a draw we can't pin anything from: no certainty at all.
        // (Revealed moves are seeded separately by the world sampler.)
        if (anyNonFourPool) predicted.guaranteedMoves.clear();
    }

    // Every role got filtered out (stale data / unusual set) or species unknown:
    // trust what we've actually seen.
    if (predicted.possibleMoves.empty()) predicted.possibleMoves = mon.moves;
    if (!mon.ability.empty()) predicted.possibleAbilities = {mon.ability};
    if (!mon.item.empty()) predicted.possibleItems = {mon.item};
    if (!mon.teraType.empty()) predicted.possibleTeraTypes = {mon.teraType};

    // Heavy-Duty Boots inference from hazard chip (foul-play's trick): entering
    // over our hazards without taking chip means Boots (barring Magic Guard);
    // taking chip rules Boots out.
    if (mon.item.empty()) {
        if (mon.tookEntryHazardDamage) {
            predicted.possibleItems.erase(
                std::remove(predicted.possibleItems.begin(), predicted.possibleItems.end(),
                            std::string("heavydutyboots")),
                predicted.possibleItems.end());
        } else if (mon.enteredWithHazards &&
                   contains(predicted.possibleItems, "heavydutyboots") &&
                   !containsId(predicted.possibleAbilities, "magicguard")) {
            predicted.possibleItems = {"heavydutyboots"};
        }
    }

    // A known Choice item locks them into their last-used move until they switch.
    const std::string& knownItem = mon.item;
    if (!mon.lastMove.empty() &&
        (knownItem == "choiceband" || knownItem == "choicespecs" ||
         knownItem == "choicescarf")) {
        predicted.possibleMoves = {mon.lastMove};
        predicted.guaranteedMoves = {mon.lastMove};
    }
    return predicted;
}

std::vector<std::string> sampleMoveset(const ObservedPokemon& mon, const data::Dex& dex,
                                       std::mt19937& rng) {
    std::vector<std::string> moves = mon.moves;

    // Choice-locked: only the locked move matters until they switch out, and
    // everything revealed is what we know — no speculative fill.
    if (!mon.lastMove.empty() &&
        (mon.item == "choiceband" || mon.item == "choicespecs" ||
         mon.item == "choicescarf")) {
        return moves;
    }

    const data::RandbatsSet* set = dex.randbats(mon.species);
    std::vector<const data::RandbatsRole*> compatible;
    if (set) {
        for (const auto& role : set->roles) {
            if (roleCompatible(role, mon)) compatible.push_back(&role);
        }
    }
    // Species unknown or every role filtered out: revealed moves only.
    if (compatible.empty()) return moves;

    const data::RandbatsRole& role = *compatible[std::uniform_int_distribution<size_t>(
        0, compatible.size() - 1)(rng)];
    std::vector<std::string> pool;
    for (const auto& m : role.moves) {
        if (!contains(moves, m)) pool.push_back(m);
    }
    std::shuffle(pool.begin(), pool.end(), rng);
    for (const auto& m : pool) {
        if (moves.size() >= 4) break;
        moves.push_back(m);
    }
    return moves;
}

}  // namespace battle
