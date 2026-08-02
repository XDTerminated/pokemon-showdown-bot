#pragma once

#include <random>
#include <string>
#include <vector>

#include "battle/battle_state.h"
#include "data/dex.h"

namespace battle {

// What an opponent's mon could be running, inferred by filtering its
// randbats roles against everything it has revealed so far.
struct PredictedSet {
    std::vector<std::string> possibleMoves;      // union of compatible roles' moves
    // Intersection across compatible roles, counting only roles whose pool is
    // exactly 4 (a bigger pool is drawn from, so nothing in it is certain);
    // empty whenever ANY compatible role has a pool != 4.
    std::vector<std::string> guaranteedMoves;
    std::vector<std::string> possibleItems;      // item ids
    std::vector<std::string> possibleAbilities;  // ability ids
    std::vector<std::string> possibleTeraTypes;
    int level = 100;
};

// Filters the species' randbats roles down to those consistent with the
// revealed moves/item/ability/tera, then unions what remains. Falls back to
// "revealed info only" for species missing from the randbats data.
PredictedSet predictSet(const ObservedPokemon& mon, const data::Dex& dex);

// One concrete 4-move set for MCTS world sampling: picks a SINGLE compatible
// role and fills from that role's pool only, seeded with the revealed moves
// and honoring the role-forced-move rules (setup roles always carry their
// setup move, bulky roles their recovery, a tera-matching attack when the
// tera type is known, Tera Blast for its role, >= 2 attacks outside Bulky
// Support — docs/randbats-generation-rules.md #1/#2). Cross-role unions
// produce move combinations no real set runs, and pool-wide pins collapsed
// every sampled world into the same one. Falls back to the revealed moves
// alone when no role matches (or a Choice lock is known).
std::vector<std::string> sampleMoveset(const ObservedPokemon& mon, const data::Dex& dex,
                                       std::mt19937& rng);

// One fully-specified hidden opponent drawn by the world sampler, following
// the generator's order species -> role -> tera -> moves -> ability -> item.
struct SampledOpponent {
    std::string species;             // display name ("Great Tusk")
    int level = 80;
    std::string role;                // randbats role name ("Bulky Support", ...)
    std::string teraType;            // what it would tera into
    std::vector<std::string> moves;  // concrete 4-move set (ids)
    std::string ability;             // id
    std::string item;                // id
};

// Samples concrete species+sets for the opponent's unrevealed team slots so
// the search can treat their bench as real switch targets instead of a flat
// hidden-count eval term. Respects the team-wide generation constraints from
// docs/randbats-generation-rules.md: species clause incl. sister species
// (Chansey/Blissey) and formes, <= 2 mons per type, <= 3 mons weak to any
// shared attacking type, one Stealth Rock setter and one Sticky Web setter
// per team, <= 1 Tera Blast user, and no Zacian/Zamazenta in the lead slot.
std::vector<SampledOpponent> sampleHiddenTeam(const std::vector<ObservedPokemon>& revealed,
                                              int hiddenCount, const data::Dex& dex,
                                              std::mt19937& rng);

}  // namespace battle
