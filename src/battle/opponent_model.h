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

// What the rest of the opponent's team already covers: the generator's
// teamDetails, which cull a second Stealth Rock / Sticky Web / hazard
// remover / screens / Heal Bell / Tera Blast user out of later sets.
struct TeamDetails {
    bool screens = false, stickyWeb = false, stealthRock = false, defog = false, rapidSpin = false,
         toxicSpikes = false, statusCure = false, teraBlast = false;
    int spikes = 0;
};
// teamDetails from what the revealed mons have shown (`except` = the mon
// whose own set is being drawn).
TeamDetails teamDetailsOf(const std::vector<ObservedPokemon>& revealed,
                          const ObservedPokemon* except = nullptr);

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
    std::string role;     // the role the draw came from ("" = species unknown)
    // P(the reveals | that role): the importance weight of this draw against
    // the uniform-over-compatible-roles proposal (the generator's role prior
    // is uniform), so a world's weight is the product over its revealed mons.
    // Move term C(n-k, 4-k) / C(n, 4) x ability / item / tera reveal terms.
    double likelihood = 1.0;
};
SampledRevealed sampleRevealedSet(const ObservedPokemon& mon, const data::Dex& dex,
                                  std::mt19937& rng, const TeamDetails* team = nullptr);
// The moves half of sampleRevealedSet for a GIVEN role (the belief-driven
// world sampler picks the role, item and ability itself and only needs the
// generator's moveset for that role, seeded with the reveals and
// PP-filtered like every other draw).
std::vector<std::string> sampleRoleMoves(const ObservedPokemon& mon, const data::RandbatsRole& role,
                                         const data::Dex& dex, std::mt19937& rng,
                                         const TeamDetails* team = nullptr);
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

// One concrete set from ONE role — the generator's randomSet for that role
// (moveset builder ported from teams.ts, seeded with `seed`; the ability
// from the per-role empirical table; the item uniform over the role's list).
// The world sampler's building block and tools/sampler_check's entry point.
SampledOpponent sampleRoleSet(const std::string& species, const data::RandbatsRole& role,
                              const std::string& teraType, const std::vector<std::string>& seed,
                              const TeamDetails& team, const data::Dex& dex, std::mt19937& rng);

// False for the damaging moves on the generator's NO_STAB list (Dragon Tail,
// Sucker Punch, U-turn, ...): it never picks one to satisfy a STAB or tera rule.
bool countsTowardStabRules(const std::string& moveId);

// Samples concrete species+sets for the opponent's unrevealed team slots so
// the search can treat their bench as real switch targets instead of a flat
// hidden-count eval term. The species prior is the generator's: a base
// species weighted min(ceil(formes/3), 3), then a uniform forme. Respects
// randomTeam's constraints: species clause incl. sister species and formes,
// <= 2 mons per type, <= 3 weak / <= 1 double-weak to any attacking type,
// Dry Skin / Fluffy as a Fire weakness, <= 4 weak to Freeze-Dry, one
// level-100 mon, the teamDetails culls (hazards / removal / screens / Heal
// Bell / one Tera Blast user incl. Ogerpon and Terapagos) and the species
// pairs of getPokemonCompatibility (Illumise/Volbeat, web and screen
// setters, Toxicroak with sun setters).
std::vector<SampledOpponent> sampleHiddenTeam(const std::vector<ObservedPokemon>& revealed,
                                              int hiddenCount, const data::Dex& dex,
                                              std::mt19937& rng);

}  // namespace battle
