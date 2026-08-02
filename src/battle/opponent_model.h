#pragma once

#include <string>
#include <vector>

#include "battle/battle_state.h"
#include "data/dex.h"

namespace battle {

// What an opponent's mon could be running, inferred by filtering its
// randbats roles against everything it has revealed so far.
struct PredictedSet {
    std::vector<std::string> possibleMoves;      // union of compatible roles' moves
    std::vector<std::string> guaranteedMoves;    // intersection: in EVERY compatible role
    std::vector<std::string> possibleItems;      // item ids
    std::vector<std::string> possibleAbilities;  // ability ids
    std::vector<std::string> possibleTeraTypes;
    int level = 100;
};

// Filters the species' randbats roles down to those consistent with the
// revealed moves/item/ability/tera, then unions what remains. Falls back to
// "revealed info only" for species missing from the randbats data.
PredictedSet predictSet(const ObservedPokemon& mon, const data::Dex& dex);

}  // namespace battle
