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
    std::vector<std::string> possibleMoves;  // union of compatible roles' moves
    // Intersection across compatible roles, counting only roles whose pool is
    // exactly 4 (a bigger pool is drawn from, so nothing in it is certain);
    // empty whenever ANY compatible role has a pool != 4.
    std::vector<std::string> guaranteedMoves;
    std::vector<std::string> possibleItems;      // item ids
    std::vector<std::string> possibleAbilities;  // ability ids
    std::vector<std::string> possibleTeraTypes;
    // Every compatible role carries an EMPTY item list: the generator gives
    // this set nothing (Jumpluff) — a known-itemless mon, not an unknown item.
    // False whenever the species is missing from the data or no role survived.
    bool knownItemless = false;
};

// Filters the species' randbats roles down to those consistent with the
// revealed moves/item/ability/tera, then unions what remains. Falls back to
// "revealed info only" for species missing from the randbats data.
PredictedSet predictSet(const ObservedPokemon& mon, const data::Dex& dex);

// STRICT fit: some role of the species carries every revealed move, the
// revealed ability, the generated item and the tera type. predictSet /
// sampleRevealedSet relax contradictory evidence (S5); this does not -- it is
// the disproof test (the Zoroark world: a revealed Rough Skin or a Frisked
// Rocky Helmet fits no Zoroark role, S9). False for a species without data.
bool anyRoleCompatible(const ObservedPokemon& mon, const data::Dex& dex);

// Turn-order Choice Scarf read (battle_manager::observeTurnOrder): true when
// something OTHER than a Scarf can explain `opp` moving before us at equal
// dex priority with `firstMoveId` — Trick Room, any weather (Swift Swim
// class), their Speed stages or paralysis, Tailwind on either side, Booster
// Energy or a speed ability in their set pool, Quark Drive / Surge Surfer
// under Electric Terrain, Grassy Glide under Grassy Terrain (+1 priority the
// dex does not carry). The read must only fire when no other explanation is
// live (state audit S12).
bool speedExplainedWithoutScarf(const BattleState& state, const ObservedPokemon& opp,
                                const std::string& firstMoveId, const data::Dex& dex);

// One concrete set for a REVEALED mon, drawn jointly from a SINGLE
// compatible role (the generator's order: role -> moves -> ability -> item):
// the 4-move set fills from that role's pool only, seeded with the revealed
// moves and honoring the role-forced-move rules (setup roles carry ONE setup
// move, bulky roles one generator recovery move, a tera-matching attack when
// the tera type is known, Tera Blast for its role, >= 2 attacks outside
// Bulky Support — docs/randbats-generation-rules.md #1/#2); the ability and
// item come from the SAME role (a Wallbreaker's Choice Band never pairs with
// a Bulky Setup's Sitrus Berry). Cross-role unions produce combinations no
// real set runs, and pool-wide pins collapsed every sampled world into the
// same one. Contradictory evidence relaxes item -> ability -> tera before
// the whole role list stands in (S5); only a species without data falls
// back to the revealed moves alone. A Choice lock does not narrow the draw:
// the sim tracks the lock itself.
struct SampledRevealed {
    std::vector<std::string> moves;
    std::string ability;  // id, empty when unknown
    std::string item;     // id, empty when unknown
};
SampledRevealed sampleRevealedSet(const ObservedPokemon& mon, const data::Dex& dex,
                                  std::mt19937& rng);
// The moves half of sampleRevealedSet.
std::vector<std::string> sampleMoveset(const ObservedPokemon& mon, const data::Dex& dex,
                                       std::mt19937& rng);

// One fully-specified hidden opponent drawn by the world sampler, following
// the generator's order species -> role -> tera -> moves -> ability -> item.
struct SampledOpponent {
    std::string species;  // display name ("Great Tusk")
    int level = 80;
    std::string role;                // randbats role name ("Bulky Support", ...)
    std::string teraType;            // what it would tera into
    std::vector<std::string> moves;  // concrete 4-move set (ids)
    std::string ability;             // id
    std::string item;                // id
};

// Samples concrete species+sets for the opponent's unrevealed team slots so
// the search can treat their bench as real switch targets instead of a flat
// hidden-count eval term. The species prior is uniform over FAMILIES (base
// species), then uniform over the family's formes — the generator draws a
// base species first, so Arceus's 18 formes are one 1/421 draw, not 18/509.
// Respects the team-wide generation constraints from
// docs/randbats-generation-rules.md: species clause incl. sister species
// (Chansey/Blissey) and formes, <= 2 mons per type, <= 3 mons weak to any
// shared attacking type, one Stealth Rock setter and one Sticky Web setter
// per team, and <= 1 Tera Blast user.
std::vector<SampledOpponent> sampleHiddenTeam(const std::vector<ObservedPokemon>& revealed,
                                              int hiddenCount, const data::Dex& dex,
                                              std::mt19937& rng);

}  // namespace battle
