#pragma once

#include <random>
#include <string>
#include <vector>

#include "battle/calc.h"
#include "data/dex.h"

namespace battle {

// The gen 9 singles randbats set generator, ported from the server's
// data/random-battles/gen9/teams.ts: moves, then the ability and item that
// follow from them, then the stats. tools/cpp/sampler_check measures it
// against sets drawn by the real one.

// What the rest of the team already covers: the generator's teamDetails, which
// cull a second Stealth Rock / Sticky Web / hazard remover / screens / Heal
// Bell / Tera Blast user out of later sets.
struct TeamDetails {
    bool screens = false, stickyWeb = false, stealthRock = false, defog = false, rapidSpin = false,
         toxicSpikes = false, statusCure = false, teraBlast = false;
    bool rain = false, sun = false, sand = false, snow = false;
    int spikes = 0;
    bool lead = false;  // the set being drawn is the team's first mon
};

struct GeneratedSet {
    std::vector<std::string> moves;  // ids
    std::string ability;             // id
    std::string item;                // id, "" = none
};

// One set of `role`. `seed` holds revealed moves, which go in first so every
// cull sees them; `knownAbility` (id) decides the item in place of the drawn one.
GeneratedSet generateSet(const std::string& species, const data::RandbatsRole& role,
                         const std::vector<std::string>& seed, const std::string& knownAbility,
                         const std::string& teraType, const TeamDetails& team,
                         const data::Dex& dex, std::mt19937& rng);

// The moves alone.
std::vector<std::string> generateMoves(const std::string& species, const data::RandbatsRole& role,
                                       const std::vector<std::string>& seed,
                                       const std::string& teraType, const TeamDetails& team,
                                       const data::Dex& dex, std::mt19937& rng);

// The stats that go with a set: no Speed investment with Trick Room or Gyro
// Ball, no Attack without a physical move, HP trimmed for Stealth Rock.
calc::Stats generatedStats(const std::string& species, int level,
                           const std::vector<std::string>& moves, const std::string& ability,
                           const std::string& item, const data::Dex& dex);

// False for the damaging moves on the generator's NO_STAB list (Dragon Tail,
// Sucker Punch, U-turn, ...): it never picks one to satisfy a STAB or tera rule.
bool countsTowardStabRules(const std::string& moveId);

}  // namespace battle
