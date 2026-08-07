#pragma once

#include <string>
#include <vector>

#include "data/dex.h"

namespace battle::randbats {

// Every item the gen9 randbats generator could hand a (species, role) pair.
//
// WHY THIS EXISTS: the `items` array in gen9randombattle.json is only the pool
// the generator draws from AFTER its rule chain declines to pick something.
// getPriorityItem() runs first, and getItem() has a long fall-through tail;
// both return items that never appear in that array. Measured before this: the
// item a mon was later revealed to hold was in predictSet's candidate list only
// 54.2% of the time (abilities, which have no such rule chain, were 98.2%).
// Confirmed species-by-species — Probopass holding Air Balloon while the data
// lists chestoberry/leftovers, Grumpig Heavy-Duty Boots, Furret Leftovers.
//
// A set the opponent's real item is not IN is strictly worse than a wide one:
// no amount of world sampling can reach it, so the search is confidently wrong
// rather than merely uncertain.
//
// Ported from ab/server/pokemon-showdown/data/random-battles/gen9/teams.ts
// (getPriorityItem 1135-1232, getItem 1325-1418), singles only.
//
// This returns a CANDIDATE SET, not the generator's single answer, so wherever
// the real generator branches on something we cannot know at inference time —
// the concrete 4-move set drawn from the role's pool, randomChance() coin
// flips, isLead, teamDetails — every reachable branch is included. Rules keyed
// on a move therefore fire when the move is merely POSSIBLE for the role.
// Consequence: the set is a superset of the truth, which is the safe direction.
std::vector<std::string> possibleItems(const std::string& speciesId,
                                       const data::RandbatsRole& role,
                                       const data::Dex& dex);

}  // namespace battle::randbats
