// Shared fixture builders for the suites: one SimMon builder, one Combatant
// builder and one scripted-frame BattleState builder. Each suite used to
// carry its own slightly different copy; this is the union of what they set.
#pragma once

#include <string>
#include <utility>
#include <vector>

#include "battle/battle_state.h"
#include "battle/calc.h"
#include "battle/request.h"
#include "bot/search/search.h"
#include "data/dex.h"
#include "protocol/message.h"

namespace fixtures {

// A calc Combatant at the randbats stat estimate for `level`, with the
// species' typing, NFE flag and weight. Unknown species leaves defaults.
inline battle::calc::Combatant makeCombatant(const data::Dex& dex, const std::string& species,
                                             int level) {
    battle::calc::Combatant c;
    c.level = level;
    c.species = species;
    if (const data::Species* s = dex.species(species)) {
        c.stats = battle::calc::estimateRandbatsStats(s->baseStats, level);
        c.types = s->types;
        c.nfe = s->nfe;
        c.weightKg = s->weightkg;
    }
    return c;
}

// One mon inside a hand-built SimState: the Combatant above plus its moves.
inline bot::search::SimMon makeSimMon(const data::Dex& dex, const std::string& species, int level,
                                      std::vector<std::string> moves) {
    bot::search::SimMon m;
    m.c = makeCombatant(dex, species, level);
    m.moves = std::move(moves);
    return m;
}

// One request-side team slot at the randbats stat estimate: ident/details,
// exact stats, "cur/max" condition (or "0 fnt"), moves, active flag.
inline battle::TeamSlot makeSlot(const data::Dex& dex, const std::string& species, int level,
                                 std::vector<std::string> moves, int hpPercent, bool active) {
    battle::TeamSlot slot;
    slot.ident = "p1: " + species;
    slot.details = species + ", L" + std::to_string(level);
    battle::calc::Stats stats;
    if (const data::Species* s = dex.species(species)) {
        stats = battle::calc::estimateRandbatsStats(s->baseStats, level);
    }
    slot.stats = {stats.atk, stats.def, stats.spa, stats.spd, stats.spe};
    const int maxHp = stats.hp > 0 ? stats.hp : 100;
    slot.condition = hpPercent <= 0
                         ? "0 fnt"
                         : std::to_string(maxHp * hpPercent / 100) + "/" + std::to_string(maxHp);
    slot.active = active;
    slot.moves = std::move(moves);
    return slot;
}

// Feeds a scripted protocol frame through a fresh BattleState as `botName`.
inline battle::BattleState makeState(const std::string& frame,
                                     const std::string& botName = "ourbot") {
    battle::BattleState state;
    for (const auto& msg : protocol::parseFrame(frame)) {
        state.observe(msg, botName);
    }
    return state;
}

}  // namespace fixtures
